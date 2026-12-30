#include "runtime/decimal_parse.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/property_access.hpp"
#include "runtime/typed_array.hpp"
#include "vm/machine.hpp"
#include "vm/modules.hpp"
#include <algorithm>
#include <array>
#include <cmath>
namespace rockjs {
std::optional<Property> Machine::ownDescriptor(Object *o, const std::string &key) {
    if (o->flavor == Flavor::Proxy)
        return proxyOwnDescriptor(o, key);
    if (const auto *shape = o->shape()) {
        int offset = shape->find(key);
        if (offset < 0)
            return {};
        return Property(o->elements[offset], shape->enumerable(unsigned(offset)), shape->writable(unsigned(offset)),
                        shape->configurable(unsigned(offset)));
    }
    auto v = own(o, key);
    if (v.is(Tag::Empty))
        return {};
    Property d{v};
    auto it = o->properties().fields.find(key);
    if (it != o->properties().fields.end())
        d = it->second;
    else if (o->flavor == Flavor::Array && key == "length") {
        d.enumerable = false;
        d.configurable = false;
    }
    uint32_t index;
    if (auto *view = payloadIf<ViewObject>(o); view && view->immutable() && indexOf(key, index)) {
        d.writable = false;
        d.configurable = false;
    }
    if (o->flavor == Flavor::ModuleNamespace)
        d.configurable = false;
    if (o->fixedStringProperty(key)) {
        d.writable = false;
        d.configurable = false;
        d.enumerable = key != "length";
    }
    if (!d.isAccessor())
        d.data() = v;
    return d;
}
Value Machine::describe(Object *o, const std::string &key) {
    auto desc = ownDescriptor(o, key);
    if (!desc)
        return {};
    const auto &d = *desc;
    static constexpr std::array dataKeys{"value", "writable", "enumerable", "configurable"};
    static constexpr std::array accessorKeys{"get", "set", "enumerable", "configurable"};
    const auto &names = d.isAccessor() ? accessorKeys : dataKeys;
    const std::array<Value, 4> values{d.isAccessor() ? d.getter() : d.data(),
                                      d.isAccessor() ? d.setter() : Value::boolean(d.writable),
                                      Value::boolean(d.enumerable), Value::boolean(d.configurable)};
    auto *result = plain(objectProto);
    auto &shape = descriptorShapes[d.isAccessor()];
    if (!shape) {
        auto *candidate = &emptyShape;
        for (const auto *name : names) {
            candidate = candidate->extend(name);
            if (!candidate)
                break;
        }
        shape = candidate ? candidate : &emptyShape;
    }
    if (shape != &emptyShape) {
        result->elements.assign(heap.allocationBudget(), values.begin(), values.end());
        result->setShape(shape);
    } else {
        for (size_t i = 0; i < names.size(); ++i)
            result->define(names[i], values[i]);
    }
    return obj(result);
}
void Machine::descriptor(Object *o, const std::string &key, Value source) {
    applyDescriptor(o, key, readDescriptor(source));
}
Machine::PropertyRequest Machine::readDescriptor(Value source) {
    if (!source.is(Tag::Object))
        error("TypeError", program.quickJSCompatibility ? "not an object" : "expected property descriptor");
    const auto *object = source.object();
    bool ownData = false;
    if (object->shape() && object->flavor == Flavor::Plain && !object->primitiveWrapper) {
        ownData = !object->prototype;
        if (object->prototype == objectProto && !objectProto->prototype && objectProto->dictionary()) {
            const auto revision = objectProto->propertyRevision();
            if (descriptorPrototypeRevision == revision) {
                ownData = true;
            } else {
                static constexpr std::array keys{"enumerable", "configurable", "value", "writable", "get", "set"};
                const auto &properties = objectProto->dictionary()->fields;
                ownData = std::none_of(keys.begin(), keys.end(), [&](const char *key) { return properties.contains(key); });
                if (ownData)
                    descriptorPrototypeRevision = revision;
            }
        }
    }
    auto read = [&](const char *key) {
        if (ownData) {
            if (const auto *value = object->readShapedField(key))
                return *value;
            return Value::empty();
        }
        return has(source.object(), key) ? get(source, key) : Value::empty();
    };
    auto readAccessor = [&](const char *name) {
        auto f = read(name);
        if (!f.is(Tag::Empty) && !f.is(Tag::Undefined) &&
            (!f.is(Tag::Object) || !f.object()->callable()))
            error("TypeError", !program.quickJSCompatibility ? "invalid accessor"
                               : name[0] == 'g' ? "invalid getter" : "invalid setter");
        return f;
    };
    Value enumerable = read("enumerable"), configurable = read("configurable"), value = read("value"),
          writable = read("writable"), getter = readAccessor("get"), setter = readAccessor("set");
    bool accessor = !getter.is(Tag::Empty) || !setter.is(Tag::Empty),
         data = !value.is(Tag::Empty) || !writable.is(Tag::Empty);
    if (accessor && data)
        error("TypeError", program.quickJSCompatibility ? "cannot have setter/getter and value or writable"
                                                       : "mixed accessor and data descriptor");
    return {enumerable, configurable, value, writable, getter, setter};
}
bool Machine::compatibleDescriptor(const Property &d, const PropertyRequest &request) {
    if (d.configurable)
        return true;
    auto [enumerable, configurable, value, writable, getter, setter] = request;
    bool accessor = !getter.is(Tag::Empty) || !setter.is(Tag::Empty);
    bool data = !value.is(Tag::Empty) || !writable.is(Tag::Empty);
    return !((!configurable.is(Tag::Empty) && truth(configurable)) ||
             (!enumerable.is(Tag::Empty) && truth(enumerable) != d.enumerable) ||
             (accessor && !d.isAccessor()) || (data && d.isAccessor()) ||
             (!d.isAccessor() && !d.writable &&
              ((!value.is(Tag::Empty) && !sameValue(value, d.data())) ||
               (!writable.is(Tag::Empty) && truth(writable)))) ||
             (d.isAccessor() && ((!getter.is(Tag::Empty) && !sameValue(getter, d.getter())) ||
                             (!setter.is(Tag::Empty) && !sameValue(setter, d.setter())))));
}
namespace {
const char *invalidTypedIndex(std::string_view key, uint32_t index) {
    if (index == UINT32_MAX) {
        const double value = parseDecimalNumber(key);
        if (!std::isfinite(value) || std::trunc(value) != value)
            return "non integer index in typed array";
        if (std::signbit(value))
            return "negative index in typed array";
    }
    return "out-of-bound index in typed array";
}

// On a non-extensible QuickJS array a sparse definition can update length
// before the new property is rejected. A packed append fails earlier.
const char *nonExtensibleIndexError(Object *array, uint32_t index) {
    if (index >= array->length) {
        const auto *length = array->findProperty("length");
        if (length && !length->writable)
            return lengthFailure(true);
        const bool packedAppend = index == array->length && index == array->elements.size() &&
                                  !array->indexedFields && std::ranges::none_of(
                                      array->elements.view(), [](Value v) { return v.is(Tag::Empty); });
        if (!packedAppend)
            array->length = index + 1;
    }
    return "object is not extensible";
}

bool globalObject(const Object *o) {
    auto *dict = o->dictionary();
    return dict && dict->initializers && dict->initializers->realm->global == o;
}
} // namespace

bool Machine::applyDescriptor(Object *o, const std::string &key, PropertyRequest request,
                              bool throwOnReject) {
    auto reject = [&](const char *message) {
        if (throwOnReject)
            error("TypeError", message);
        return false;
    };
    if (o->flavor == Flavor::Proxy)
        return proxyDefine(o, key, request, throwOnReject && program.quickJSCompatibility) ||
               reject(program.quickJSCompatibility ? "proxy: defineProperty exception" : "proxy rejected descriptor");
    auto &[enumerable, configurable, value, writable, getter, setter] = request;
    bool accessor = !getter.is(Tag::Empty) || !setter.is(Tag::Empty),
         data = !value.is(Tag::Empty) || !writable.is(Tag::Empty);
    if (o->flavor == Flavor::ModuleNamespace && !static_cast<ModuleNamespace *>(o)->ordinaryKey(key)) {
        auto current = ownDescriptor(o, key);
        if (!current || accessor || (!configurable.is(Tag::Empty) && truth(configurable)) ||
            (!enumerable.is(Tag::Empty) && !truth(enumerable)) ||
            (!writable.is(Tag::Empty) && !truth(writable)) ||
            (!value.is(Tag::Empty) && !sameValue(value, current->data())))
            return reject("invalid descriptor for a module export");
        return true;
    }
    uint32_t index;
    if (auto *view = payloadIf<ViewObject>(o); view && numericIndex(key, index)) {
        if (index >= view->length())
            return reject(throwOnReject && program.quickJSCompatibility ? invalidTypedIndex(key, index)
                                                                         : "invalid indexed descriptor");
        if (view->immutable()) {
            auto current = value.is(Tag::Empty) ? Value{} : typedElement(*view, index);
            return compatibleDescriptor(Property(current, true, false, false), request) ||
                   reject("cannot redefine an immutable element");
        }
        if (accessor ||
            (!configurable.is(Tag::Empty) && !truth(configurable)) ||
            (!enumerable.is(Tag::Empty) && !truth(enumerable)) ||
            (!writable.is(Tag::Empty) && !truth(writable)))
            return reject(program.quickJSCompatibility ? "invalid descriptor flags" : "invalid indexed descriptor");
        if (!value.is(Tag::Empty))
            setTypedElement(*view, index, value);
        return true;
    }
    bool length = o->flavor == Flavor::Array && key == "length";
    if (length && !value.is(Tag::Empty))
        value = Value::number(arrayLength(value));
    auto previous = ownDescriptor(o, key);
    if (!previous && !o->extensible) {
        if (program.quickJSCompatibility && o->flavor == Flavor::Array && indexOf(key, index))
            return reject(nonExtensibleIndexError(o, index));
        return reject("object is not extensible");
    }
    Property d({}, false, false, false);
    if (previous) {
        d = *previous;
        if (!compatibleDescriptor(d, request))
            return reject(program.quickJSCompatibility ? "property is not configurable" : "cannot redefine property");
    }
    if (o->fixedStringProperty(key))
        return true;
    if (accessor || data)
        d.setAccessor(accessor);
    if (!enumerable.is(Tag::Empty))
        d.enumerable = truth(enumerable);
    if (!configurable.is(Tag::Empty))
        d.configurable = truth(configurable);
    if (!writable.is(Tag::Empty))
        d.writable = truth(writable);
    if (previous && data && program.quickJSCompatibility && globalObject(o)) {
        // Data bindings on the QuickJS global retain a cleared writable bit
        // until the binding changes kind. Converting an accessor starts with
        // a writable binding unless the descriptor explicitly clears it.
        if (previous->isAccessor())
            d.writable = writable.is(Tag::Empty) || truth(writable);
        else if (!previous->writable)
            d.writable = false;
    }
    if (!value.is(Tag::Empty))
        d.data() = value;
    if (!getter.is(Tag::Empty))
        d.getter() = getter;
    if (!setter.is(Tag::Empty))
        d.setter() = setter;
    // Redefining a plain array element with unchanged flags can retain the
    // dense representation. Extensibility and descriptor checks happened above.
    if (o->flavor == Flavor::Array && !o->indexedFields && !d.isAccessor() &&
        d.writable && d.enumerable && d.configurable && indexOf(key, index) &&
        index <= o->elements.size() && (!o->dictionary() || !o->dictionary()->sparse)) {
        if (index >= o->length) {
            const auto *field = o->findProperty("length");
            if (field && !field->writable)
                return reject(lengthFailure(program.quickJSCompatibility));
        }
        element(o, index, d.data());
        return true;
    }
    if (o->shape() && !d.isAccessor() && o->tryDefineShaped(key, d.data(), d.enumerable, d.writable, d.configurable))
        return true;
    o->materializeProperties();
    bool resized = true;
    if (length) {
        if (!value.is(Tag::Empty))
            resized = resizeArray(o, uint32_t(value.asNumber()));
        d.data() = Value::number(o->length);
    }
    uint32_t i;
    if (o->indexed() && indexOf(key, i)) {
        if (o->flavor == Flavor::Array && i >= o->length) {
            auto length = o->properties().fields.find("length");
            if (length != o->properties().fields.end() && !length->second.writable)
                return reject(lengthFailure(program.quickJSCompatibility));
        }
        if (auto *mapped = mappedArgument(o, i)) {
            if (!value.is(Tag::Empty))
                *mapped = value;
            if (d.isAccessor() || !d.writable)
                argumentMap(o)[i] = -1;
        }
        if (i < o->elements.size())
            o->elements.edit(heap.allocationBudget())[i] = Value::empty();
        o->eraseSparse(i);
        if (o->flavor == Flavor::Array && i >= o->length)
            o->length = i + 1;
    }
    if (!o->indexedFields && indexOf(key, i))
        o->indexedFields = true;
    auto &storage = o->ensureProperties();
    auto [entry, added] = storage.insert(key);
    entry = d;
    if (!added)
        ++storage.revision;
    if (!resized)
        return reject(program.quickJSCompatibility ? "not configurable" : "cannot delete fixed array element");
    return true;
}
bool Machine::setFrom(Object *target, const std::string &key, Value value, Value receiver, bool throwOnReject) {
    auto *dest = receiver.is(Tag::Object) ? receiver.object() : nullptr;
    if (target == dest && target->flavor == Flavor::Array && key == "length")
        return setArrayLength(target, value, throwOnReject);
    for (auto *o = target; o; o = o->prototype) {
        uint32_t index;
        if (auto *view = payloadIf<ViewObject>(o); view && numericIndex(key, index)) {
            if (dest == o)
                return setTypedElement(*view, index, value);
            if (view->immutable())
                return false;
            if (index >= view->length())
                return true;
        }
        if (o->flavor == Flavor::Proxy)
            return proxySet(o, &key, value, receiver, throwOnReject);
        if (o->flavor == Flavor::ModuleNamespace)
            return false;
        auto desc = ownDescriptor(o, key);
        if (!desc)
            continue;
        if (desc->isAccessor()) {
            if (desc->setter().is(Tag::Undefined)) {
                if (throwOnReject)
                    error("TypeError", "no setter for property");
                return false;
            }
            call(desc->setter(), receiver, {&value, 1});
            return true;
        }
        if (!desc->writable) {
            if (throwOnReject)
                error("TypeError", propertyMessage(PropertyFailure::ReadOnly, key));
            return false;
        }
        if (o == dest && o != target && o->flavor == Flavor::Array && !o->indexedFields &&
            indexOf(key, index) && index < o->elements.size() && !o->elements[index].is(Tag::Empty)) {
            o->elements.edit(heap.allocationBudget())[index] = value;
            return true;
        }
        break;
    }
    if (!dest)
        return false;
    // In compatibility mode a different, non-extensible receiver cannot
    // accept a data store. A setter or a direct indexed write handled above
    // takes precedence. Proxy receivers still run their descriptor traps.
    if (dest != target && !dest->extensible && program.quickJSCompatibility &&
        dest->flavor != Flavor::Proxy) {
        if (throwOnReject)
            error("TypeError", "object is not extensible");
        return false;
    }
    // Looking up an export descriptor would evaluate the deferred module.
    if (dest->flavor == Flavor::ModuleNamespace && static_cast<ModuleNamespace *>(dest)->isDeferred())
        return false;
    if (dest->shape()) {
        const int offset = dest->shape()->find(key);
        if (offset >= 0) {
            if (!dest->shape()->writable(unsigned(offset)))
                return false;
            dest->elements.edit(heap.allocationBudget())[offset] = value;
            return true;
        }
        if (!dest->extensible)
            return false;
        dest->define(key, value);
        return true;
    }
    auto existing = ownDescriptor(dest, key);
    if (existing && (existing->isAccessor() || !existing->writable))
        return false;
    // Direct assignment checks extensibility before defining the element.
    // A proxy receiver must still run its defineProperty trap.
    if (!existing && dest->flavor == Flavor::Array && !dest->extensible)
        return false;
    auto attr = existing ? Value::empty() : Value::boolean(true);
    return applyDescriptor(dest, key, {attr, attr, value, attr, Value::empty(), Value::empty()}, throwOnReject);
}
} // namespace rockjs
