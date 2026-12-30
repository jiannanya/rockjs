#include "frontend/lexer.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/property_access.hpp"
#include "runtime/typed_array.hpp"
#include "vm/machine.hpp"
#include "vm/modules.hpp"
#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
namespace rockjs {
void FunctionObject::trace(Marker &marker) {
    Object::trace(marker);
    tracePayload(marker, data);
    if (data.body && data.body->recyclable)
        data.body->referenced = true;
}

namespace {
bool eraseShaped(Object *object, int offset) {
    if (offset < 0)
        return true;
    if (object->eraseShapedFields(uint32_t(1) << offset))
        return true;
    object->materializeProperties();
    return false;
}
} // namespace
Value Machine::text(std::string_view s) {
    if (s.size() > 10 && std::ranges::all_of(s, [](unsigned char byte) { return byte < 128; }))
        return copyString(s);
    return string(utf16(s));
}
Value Machine::stringValue(Value v) {
    // Preserve the string returned by a conversion hook, including its
    // compact storage and any shared slices.
    if (v.is(Tag::Object))
        v = primitive(v, "string");
    if (v.is(Tag::String))
        return v;
    if (v.is(Tag::Number)) {
        const auto value = v.asNumber();
        const bool small = value >= 0 && value < 1024 && value == std::trunc(value);
        auto convert = [&] {
            NumberTextBuffer buffer;
            const auto digits = numberText(value, buffer);
            if (digits.size() <= FlatStringStorage<char16_t>::inlineCapacity)
                return string(std::u16string(digits.begin(), digits.end()));
            if (digits.size() >= 16)
                heap.chargeStorage(digits.size());
            return Value::stringReference(heap.makeString(digits));
        };
        if (small) {
            const auto index = size_t(value);
            if (index >= smallNumberStrings.size())
                smallNumberStrings.resize(std::max<size_t>(32, std::bit_ceil(index + 1)));
            auto &slot = smallNumberStrings[index];
            if (!slot.is(Tag::Undefined))
                return slot;
            return slot = convert();
        }
        return convert();
    }
    return string(toString(v));
}
Value Machine::array(std::span<const Value> values) {
    auto *a = make(Flavor::Array, arrayProto);
    a->elements.assign(heap.allocationBudget(), values.begin(), values.end());
    a->length = uint32_t(values.size());
    return obj(a);
}
void Machine::element(Object *o, uint32_t i, Value value) {
    // A gap permanently ends QuickJS's packed-array assignment behavior,
    // even if later writes fill every hole.
    if (i > o->elements.size() && o->flavor == Flavor::Array && program.quickJSCompatibility)
        o->indexedFields = true;
    if (i < o->elements.size())
        o->elements.edit(heap.allocationBudget())[i] = value;
    else if (i == o->elements.size() || (i < 65536 && i < o->elements.size() + 128)) {
        o->elements.resize(heap.allocationBudget(), size_t(i) + 1, Value::empty());
        o->elements.edit(heap.allocationBudget())[i] = value;
        o->eraseSparse(i);
    } else
        o->ensureProperties().ensureSparseElements()[i] = value;
    if (o->flavor == Flavor::Array && i >= o->length)
        o->length = i + 1;
    if (auto *mapped = mappedArgument(o, i))
        *mapped = value;
}
Value Machine::own(Object *o, const std::string &k) {
    if (o->flavor == Flavor::ModuleNamespace) {
        auto &space = *static_cast<ModuleNamespace *>(o);
        if (const auto *binding = space.find(*this, k))
            return space.graph.read(*this, *binding);
    }
    if (o->shape()) {
        const auto *slot = o->readShapedField(k);
        return slot ? *slot : Value::empty();
    }
    if (o->fixedStringProperty(k)) {
        if (k == "length")
            return Value::number(o->primitiveValue().stringCell()->length);
        uint32_t i;
        indexOf(k, i);
        return string(std::u16string(o->primitiveValue().string().substr(i, 1)));
    }
    if (payloadIf<ViewObject>(o)) {
        uint32_t i;
        if (numericIndex(k, i))
            return i < payload<ViewObject>(o).length() ? typedElement(payload<ViewObject>(o), i)
                                                       : Value::empty();
    }
    if (o->indexed()) {
        if (k == "length" && o->flavor == Flavor::Array)
            return Value::number(o->length);
        uint32_t i;
        if (indexOf(k, i)) {
            if (auto *mapped = mappedArgument(o, i))
                return *mapped;
            if (i < o->elements.size() && !o->elements[i].is(Tag::Empty))
                return o->elements[i];
            auto it = o->properties().sparseElements().find(i);
            if (it != o->properties().sparseElements().end())
                return it->second;
        }
    }
    auto *field = o->findProperty(k);
    return field ? field->value() : Value::empty();
}
// This part of the lookup does not read values or materialize deferred descriptors.
bool Machine::hasOrdinaryOwnProperty(Object *o, const std::string &key) {
    if (o->shape())
        return o->shape()->find(key) >= 0;
    if (o->fixedStringProperty(key))
        return true;
    if (o->indexed()) {
        if (o->flavor == Flavor::Array && key == "length")
            return true;
        uint32_t index;
        if (indexOf(key, index)) {
            if (mappedArgument(o, index) ||
                (index < o->elements.size() && !o->elements[index].is(Tag::Empty)))
                return true;
            if (auto *storage = o->dictionary(); storage && storage->sparseElements().contains(index))
                return true;
        }
    }
    return (o->deferredArrayMethods && hasDeferredArrayProperty(key)) || o->hasNamedProperty(key);
}
namespace {
std::optional<bool> numericPropertyPresence(Object *object, Value key) {
    if (!key.is(Tag::Number))
        return {};
    const double index = key.asNumber();
    if (auto *view = payloadIf<ViewObject>(object)) {
        // Numeric negative zero names "0". Other numeric keys are canonical
        // and cannot resolve an inherited property of an integer-indexed view.
        return index >= 0 && index < view->length() && std::trunc(index) == index;
    }
    if (object->primitiveWrapper) {
        const auto wrapped = object->primitiveValue();
        if (wrapped.is(Tag::String) && index >= 0 && index < wrapped.stringCell()->length && std::trunc(index) == index)
            return true;
    }
    // String wrappers may still have own or inherited properties outside the string.
    return {};
}
} // namespace
bool Machine::has(Object *object, Value key) {
    if (auto present = numericPropertyPresence(object, key))
        return *present;
    return has(object, propertyKey(key));
}
bool Machine::hasOwnProperty(Object *object, Value key) {
    if (auto present = numericPropertyPresence(object, key))
        return *present;
    return hasOwnProperty(object, propertyKey(key));
}
bool Machine::hasOwnProperty(Object *o, const std::string &key) {
    if (o->flavor == Flavor::Proxy || o->flavor == Flavor::ModuleNamespace)
        return ownDescriptor(o, key).has_value();
    if (auto *view = payloadIf<ViewObject>(o)) {
        uint32_t index;
        if (numericIndex(key, index))
            return index < view->length();
    }
    return hasOrdinaryOwnProperty(o, key);
}
bool Machine::has(Object *o, const std::string &key) {
    if (isPrivateKey(key)) {
        if (program.quickJSCompatibility && static_cast<Symbol *>(symbolKeys.at(key).cell())->pendingPrivateBrand)
            error("TypeError", "expecting <brand> private field");
        auto *property = privateProperty(obj(o), key);
        // QuickJS tests for a getter when checking a private accessor
        // brand. A setter-only property is still writable.
        return property && (!program.quickJSCompatibility || !property->isAccessor() ||
                            property->getter().is(Tag::Object));
    }
    for (; o; o = o->prototype) {
        if (o->flavor == Flavor::Proxy)
            return proxyHas(o, key);
        if (o->flavor == Flavor::ModuleNamespace)
            return static_cast<ModuleNamespace *>(o)->find(*this, key) || o->hasNamedProperty(key);
        if (auto *view = payloadIf<ViewObject>(o)) {
            uint32_t index;
            if (numericIndex(key, index))
                return index < view->length();
        }
        if (hasOrdinaryOwnProperty(o, key))
            return true;
    }
    return false;
}
Value Machine::getIndex(Value base, Value key, std::optional<Signal> *escape) {
    if (base.is(Tag::Object) && key.is(Tag::Number) && key.asNumber() >= 0 &&
        key.asNumber() < UINT32_MAX && key.asNumber() == std::trunc(key.asNumber())) {
        auto i = uint32_t(key.asNumber());
        auto *o = base.object();
        if (payloadIf<ViewObject>(o))
            return i < payload<ViewObject>(o).length() ? typedElement(payload<ViewObject>(o), i)
                                                       : Value{};
        if (o->flavor == Flavor::Array && i < o->elements.size() && !o->elements[i].is(Tag::Empty))
            return o->elements[i];
        if (o->flavor == Flavor::Proxy)
            return proxyGet(o, base, nullptr, -1, key);
    }
    if (base.is(Tag::Object) && key.is(Tag::String)) {
        auto *object = base.object();
        if (auto value = readForwardedField(object, key); !value.is(Tag::Empty))
            return value;
        if (object->flavor == Flavor::Proxy)
            return proxyGet(object, base, nullptr, -1, key);
        auto *shape = object->shape();
        if (shapeKeys && shape && !shape->nonEnumerable) {
            const auto &entry = (*shapeKeys)[shapeKeysSlot(*shape)];
            if (entry.shape == shape && entry.values) {
                const auto &keys = entry.values->values;
                const auto *wanted = key.stringCell();
                const auto match = std::ranges::find_if(keys, [wanted](Value name) { return name.stringCell() == wanted; });
                if (match != keys.end())
                    return object->elements[match - keys.begin()];
            }
        }
        if (shape) {
            const auto slot = computedOffset(shape, key.stringCell());
            if (slot >= 0)
                return object->elements[slot];
        }
    }
    if (base.nullish())
        return typeError(rejectedIndex(base, key, KeyAccess::Read, program.quickJSCompatibility), escape);
    return get(base, propertyKey(key));
}
bool Machine::canCreateDenseIndex(const Object *o, uint32_t index) const {
    if (!o->extensible || o->indexedFields)
        return false;
    if (o->dictionary() && (!o->dictionary()->sparseElements().empty() ||
                          (index >= o->length && o->dictionary()->fields.contains("length"))))
        return false;
    for (auto *p = o->prototype; p; p = p->prototype)
        if (p->flavor == Flavor::Proxy || p->flavor == Flavor::ModuleNamespace || p->indexedFields ||
            payloadIf<ViewObject>(p) || p->stringBox())
            return false;
    return true;
}
bool Machine::canAppendDense(Object *o) const {
    return o->flavor == Flavor::Array && o->length == o->elements.size() && canCreateDenseIndex(o, o->length);
}
void Machine::setIndex(Value base, Value key, Value value, bool strict) {
    if (base.is(Tag::Object) && key.is(Tag::Number) && key.asNumber() >= 0 &&
        key.asNumber() < UINT32_MAX && key.asNumber() == std::trunc(key.asNumber())) {
        auto i = uint32_t(key.asNumber());
        auto *o = base.object();
        if (o->flavor == Flavor::Proxy)
            return assignProxy(o, nullptr, value, base, strict, key);
        if (auto *view = payloadIf<ViewObject>(o)) {
            if (!setTypedElement(*view, i, value) && strict)
                error("TypeError", "cannot assign an immutable element");
            return;
        }
        if (o->flavor == Flavor::Array) {
            const auto size = o->elements.size();
            if (i < size && (!o->elements[i].is(Tag::Empty) || canCreateDenseIndex(o, i))) {
                o->elements.edit(heap.allocationBudget())[i] = value;
                return;
            }
            // A pre-sized array can have unwritten indices beyond its dense prefix.
            if (i == size && canCreateDenseIndex(o, i)) {
                o->elements.push_back(heap.allocationBudget(), value, i < o->length ? o->length : UINT32_MAX);
                o->length = std::max(o->length, i + 1);
                return;
            }
        }
    }
    if (base.is(Tag::Object) && key.is(Tag::String)) {
        if (base.object()->flavor == Flavor::Proxy)
            return assignProxy(base.object(), nullptr, value, base, strict, key);
        if (auto *shape = base.object()->shape()) {
            const auto slot = computedOffset(shape, key.stringCell());
            if (slot >= 0 && shape->writable(slot)) {
                base.object()->elements.edit(heap.allocationBudget())[slot] = value;
                return;
            }
        }
    }
    if (base.nullish() && !program.quickJSCompatibility)
        error("TypeError", "cannot assign property of null or undefined");
    set(base, propertyKey(key), value, strict);
}
Property *Machine::cachedOwn(Object *object, int id) {
    auto &entry = namedCache[((reinterpret_cast<uintptr_t>(object) >> 4) ^ unsigned(id))];
    if (entry.owner == object && entry.revision == object->propertyRevision() && entry.name == id)
        return entry.property;
    auto *property = object->findProperty(program.strings[id]);
    entry = {object, object->propertyRevision(), id, property};
    return entry.property;
}
// A miss has no observable effects. The caller can retry the full property operation.
bool Machine::canCacheOrdinaryField(Object *o, int key) {
    if (o->flavor == Flavor::Proxy || o->flavor == Flavor::ModuleNamespace || o->indexed() || o->stringBox())
        return false;
    return !(o->deferredArrayFields || o->flavor == Flavor::Regex) ||
           readInlineOwnField(*o, program.strings[key]).is(Tag::Empty);
}
const Value *Machine::ordinaryDataField(Object *o, int key) {
    for (; o; o = o->prototype) {
        if (auto *shape = o->shape()) {
            int slot = shapedOffset(shape, key);
            if (slot >= 0)
                return &o->elements[slot];
        } else {
            if (!canCacheOrdinaryField(o, key))
                return nullptr;
            if (auto *p = cachedOwn(o, key))
                return p->isAccessor() ? nullptr : &p->data();
        }
    }
    return nullptr;
}
Value *Machine::writableDataField(Object *o, int key) {
    if (auto *shape = o->shape()) {
        const int slot = shapedOffset(shape, key);
        if (slot < 0 || !shape->writable(unsigned(slot)))
            return nullptr;
        return &o->elements.edit(heap.allocationBudget())[slot];
    }
    auto *p = canCacheOrdinaryField(o, key) ? cachedOwn(o, key) : nullptr;
    return p && !p->isAccessor() && p->writable ? &p->data() : nullptr;
}
Value Machine::readFunctionMetadata(Object *function, std::string_view key) {
    // Reading these values does not require allocating the constructor's
    // prototype. Writes and reflection still use the ordinary descriptors.
    const auto &state = payload<FunctionObject>(function);
    if (!state.propertiesPending || state.realm != realmRecord)
        return Value::empty();
    if (key == "length")
        return Value::number(state.body->params);
    if (key == "name") {
        const auto index = state.body->nameAtom;
        if (index < 0)
            return string({});
        if (size_t(index) < literals.size())
            return literal(index);
    }
    return Value::empty();
}
Value Machine::getNamed(Value base, int id, std::optional<Signal> *escape) {
    const auto &key = program.strings[id];
    auto virtualKey = [&] {
        return key.empty() || (key.front() >= '0' && key.front() <= '9') || key.front() == '-' ||
               key == "NaN" || key == "Infinity";
    };
    Object *o;
    switch (base.tag()) {
    case Tag::Object:
        o = base.object();
        if (o->shape()) {
            int offset = shapedOffset(o->shape(), id);
            if (offset >= 0)
                return o->elements[offset];
            o = o->prototype;
        } else if (o->flavor == Flavor::Typed && !o->dictionary() && !virtualKey())
            o = o->prototype;
        break;
    case Tag::Number:
        o = primitivePrototype(Tag::Number);
        break;
    case Tag::Boolean:
        o = primitivePrototype(Tag::Boolean);
        break;
    case Tag::BigInt:
        o = symbolOrBigIntPrototype(Tag::BigInt);
        break;
    case Tag::Symbol:
        o = symbolOrBigIntPrototype(Tag::Symbol);
        break;
    case Tag::String:
        if (key == "length")
            return Value::number(base.stringCell()->length);
        if (virtualKey())
            return get(base, key);
        o = primitivePrototype(Tag::String);
        break;
    default:
        if (!isPrivateKey(key))
            return typeError(propertyMessage(PropertyFailure::Read, key, base), escape);
        return get(base, key);
    }
    for (; o; o = o->prototype) {
        if (o->shape()) {
            int offset = shapedOffset(o->shape(), id);
            if (offset >= 0)
                return o->elements[offset];
            continue;
        }
        if (o->flavor == Flavor::Proxy)
            return proxyGet(o, base, &key, id);
        if (o->flavor == Flavor::ModuleNamespace)
            return getFrom(o, key, base);
        if (o->flavor == Flavor::Array && key == "length")
            return Value::number(o->length);
        if (o->flavor == Flavor::Function && !o->dictionary())
            if (auto value = readFunctionMetadata(o, key); !value.is(Tag::Empty))
                return value;
        if (auto value = readInlineOwnField(*o, key); !value.is(Tag::Empty))
            return value;
        if ((o->indexed() && virtualKey()) || (o->stringBox() && (virtualKey() || key == "length")))
            return get(base, key);
        if (auto *p = cachedOwn(o, id)) {
            if (!p->isAccessor())
                return p->data();
            const auto getter = p->getter();
            // Resolve the descriptor normally so own properties, replaced
            // accessors and intervening proxies retain their full behavior.
            if (base.is(Tag::Object) && base.object()->flavor == Flavor::Typed &&
                getter.is(Tag::Object) && getter.object()->flavor == Flavor::Native &&
                getter.object()->functionIndex() == int(Native::ViewLength) && !hasNativeStackLimit() &&
                frames.size() < stackProbeDepth && protectedDepth < int(stackProbeDepth))
                return Value::number(payload<ViewObject>(base.object()).length());
            return getter.is(Tag::Undefined) ? Value{} : call(getter, base, {});
        }
    }
    return {};
}
// The receiver has an ordinary shape and no own slot with this key.
bool Machine::extendField(Object *o, int key, Value value) {
    if (!o->extensible)
        return false;
    if (o->shape()->nonWritable && shapedOffset(o->shape(), key) >= 0)
        return false;
    for (auto *p = o->prototype; p; p = p->prototype) {
        if (p->shape()) {
            if (int offset = shapedOffset(p->shape(), key); offset >= 0) {
                if (!p->shape()->writable(unsigned(offset)))
                    return false;
                break;
            }
        } else {
            if (p->flavor == Flavor::Proxy || p->flavor == Flavor::ModuleNamespace || p->indexed() || p->stringBox())
                return false;
            if (auto *descriptor = cachedOwn(p, key)) {
                if (descriptor->isAccessor() || !descriptor->writable)
                    return false;
                break;
            }
        }
    }
    defineNamed(o, key, value);
    return true;
}
void Machine::setNamed(Value base, int id, Value value, bool strict) {
    if (base.is(Tag::Object) && base.object()->flavor == Flavor::Array &&
        program.strings[id] == "length" && value.is(Tag::Number)) {
        auto *o = base.object();
        if (value.asNumber() >= 0 && value.asNumber() <= UINT32_MAX &&
            value.asNumber() == std::trunc(value.asNumber()) && !o->indexedFields &&
            o->properties().sparseElements().empty() && !o->properties().fields.contains("length")) {
            auto n = uint32_t(value.asNumber());
            if (o->elements.size() > n)
                o->elements.resize(heap.allocationBudget(), n);
            o->length = n;
            return;
        }
    }
    if (base.is(Tag::Object) && !base.object()->indexed()) {
        if (trySetInlineRegExpIndex(*base.object(), program.strings[id], value))
            return;
        if (auto *shape = base.object()->shape()) {
            auto *o = base.object();
            if (!o->prototype && o->extensible && !shape->nonWritable && !isPrivateKey(program.strings[id])) {
                defineNamed(o, id, value);
                return;
            }
            int offset = shapedOffset(shape, id);
            if (offset >= 0 && shape->writable(unsigned(offset))) {
                o->elements.edit(heap.allocationBudget())[offset] = value;
                return;
            }
            if (offset < 0 && extendField(o, id, value))
                return;
        } else if (auto *p = cachedOwn(base.object(), id); p && !p->isAccessor() && p->writable) {
            p->data() = value;
            return;
        }
    }
    set(base, program.strings[id], value, strict);
}
Value Machine::get(Value base, const std::string &k) {
    if (isPrivateKey(k)) {
        auto *p = privateProperty(base, k);
        if (!p || (p->isAccessor() && !p->getter().is(Tag::Object)))
            error("TypeError", "private element is not readable");
        return p->isAccessor() ? call(p->getter(), base, {}) : p->data();
    }
    Object *o = nullptr;
    switch (base.tag()) {
    case Tag::Object:
        o = base.object();
        break;
    case Tag::String: {
        if (k == "length")
            return Value::number(base.stringCell()->length);
        uint32_t i;
        if (indexOf(k, i) && i < base.stringCell()->length)
            return string(std::u16string(base.string().substr(i, 1)));
        o = primitivePrototype(Tag::String);
        break;
    }
    case Tag::BigInt:
        o = symbolOrBigIntPrototype(Tag::BigInt);
        break;
    case Tag::Symbol:
        o = symbolOrBigIntPrototype(Tag::Symbol);
        break;
    case Tag::Number:
        o = primitivePrototype(Tag::Number);
        break;
    case Tag::Boolean:
        o = primitivePrototype(Tag::Boolean);
        break;
    default:
        error("TypeError", propertyMessage(PropertyFailure::Read, k, base));
    }
    return getFrom(o, k, base);
}
Value Machine::getFrom(Object *o, const std::string &k, Value receiver) {
    for (; o; o = o->prototype) {
        if (o->shape()) {
            if (const auto *slot = o->readShapedField(k))
                return *slot;
            continue;
        }
        if (o->flavor == Flavor::Proxy)
            return proxyGet(o, receiver, &k);
        if (o->flavor == Flavor::ModuleNamespace) {
            auto result = own(o, k);
            return result.is(Tag::Empty) ? Value{} : result;
        }
        if (o->flavor == Flavor::Function && !o->dictionary())
            if (auto value = readFunctionMetadata(o, k); !value.is(Tag::Empty))
                return value;
        if (auto value = readInlineOwnField(*o, k); !value.is(Tag::Empty))
            return value;
        auto *field = o->findProperty(k);
        if (field && field->isAccessor()) {
            if (field->getter().is(Tag::Undefined))
                return {};
            return call(field->getter(), receiver, {});
        }
        if (field && !o->indexed())
            return field->data();
        if (o->indexed() || o->stringBox()) {
            Value v = own(o, k);
            if (!v.is(Tag::Empty))
                return v;
            uint32_t i;
            if (payloadIf<ViewObject>(o) && numericIndex(k, i))
                return {};
        }
    }
    return {};
}
uint32_t Machine::arrayLength(Value value) {
    auto count = uint32(number(value));
    if (number(value) != count)
        error("RangeError", "invalid array length");
    return count;
}
bool Machine::setArrayLength(Object *array, Value value, bool throwOnReject) {
    auto writable = [&] {
        const auto *field = array->findProperty("length");
        return !field || field->writable;
    };
    auto reject = [&](const char *message) {
        if (throwOnReject)
            error("TypeError", message);
        return false;
    };
    // Conversion can change the descriptor. QuickJS converts even for an
    // initially read-only length when the array is the receiver.
    const bool compat = program.quickJSCompatibility;
    if (!compat && !writable())
        return reject(lengthFailure(false));
    const auto length = arrayLength(value);
    if (!writable() && (compat || length != array->length))
        return reject(lengthFailure(compat));
    if (resizeArray(array, length))
        return true;
    return reject(compat ? "not configurable" : "cannot delete fixed array element");
}
bool Machine::resizeArray(Object *o, uint32_t requested) {
    uint32_t len = requested;
    if (len < o->length) {
        for (const auto &[name, property] : o->properties().fields) {
            uint32_t index;
            if (!property.configurable && indexOf(name, index) && index >= len)
                len = index + 1;
        }
        if (o->dictionary())
            o->dictionary()->eraseIndicesFrom(len);
    }
    if (o->elements.size() > len)
        o->elements.resize(heap.allocationBudget(), len);
    if (len < o->length)
        if (o->dictionary() && o->dictionary()->sparse)
            std::erase_if(*o->dictionary()->sparse, [&](auto &kv) { return kv.first >= len; });
    o->length = len;
    return o->length == requested;
}
void Machine::set(Value base, const std::string &k, Value value, bool strict) {
    if (isPrivateKey(k)) {
        auto *p = privateProperty(base, k);
        if (!p || (p->isAccessor() ? !p->setter().is(Tag::Object) : !p->writable))
            error("TypeError", "private element is not writable");
        if (p->isAccessor())
            call(p->setter(), base, {&value, 1});
        else
            p->data() = value;
        return;
    }
    if (!base.is(Tag::Object)) {
        if (base.nullish() || (!setFrom(toObject(base), k, value, base) && strict))
            error("TypeError", propertyMessage(PropertyFailure::Write, k, base));
        return;
    }
    auto *o = base.object();
    if (trySetInlineRegExpIndex(*o, k, value))
        return;
    if (auto *view = payloadIf<ViewObject>(o)) {
        uint32_t i;
        if (numericIndex(k, i)) {
            if (!setTypedElement(*view, i, value) && strict)
                error("TypeError", "cannot assign an immutable element");
            return;
        }
    }
    if (o->flavor == Flavor::Array && k == "length") {
        setArrayLength(o, value, strict);
        return;
    }

    uint32_t idx;
    bool indexed = o->indexed() && indexOf(k, idx);
    if (indexed && !o->properties().fields.contains(k) && own(o, k).tag() != Tag::Empty) {
        element(o, idx, value);
        return;
    }
    for (auto *ancestor = o; ancestor; ancestor = ancestor->prototype) {
        if (ancestor->flavor == Flavor::ModuleNamespace) {
            if (strict)
                error("TypeError", "module namespace does not accept assignments");
            return;
        }
        if (ancestor->flavor == Flavor::Proxy)
            return assignProxy(ancestor, &k, value, base, strict);
        if (ancestor->flavor == Flavor::Typed) {
            uint32_t index;
            if (numericIndex(k, index)) {
                if (!setFrom(ancestor, k, value, base) && strict)
                    error("TypeError", "cannot set indexed property");
                return;
            }
        }
        if (ancestor->fixedStringProperty(k)) {
            if (strict)
                error("TypeError", propertyMessage(PropertyFailure::FixedString, k));
            return;
        }
        if (ancestor->shape()) {
            const auto offset = ancestor->shape()->find(k);
            if (offset >= 0) {
                if (!ancestor->shape()->writable(unsigned(offset))) {
                    if (strict)
                        error("TypeError", propertyMessage(PropertyFailure::ReadOnly, k));
                    return;
                }
                if (ancestor == o) {
                    o->elements.edit(heap.allocationBudget())[offset] = value;
                    return;
                }
                break;
            }
            continue;
        }
        auto *field = ancestor->findProperty(k);
        if (!field)
            continue;
        if (field->isAccessor()) {
            if (!field->setter().is(Tag::Undefined)) {
                call(field->setter(), base, std::span<const Value>(&value, 1));
                return;
            }
            if (strict)
                error("TypeError", program.quickJSCompatibility ? "no setter for property" : "property has no setter");
            return;
        }
        if (!field->writable) {
            if (strict)
                error("TypeError", propertyMessage(PropertyFailure::ReadOnly, k));
            return;
        }
        if (ancestor == o) {
            field->data() = value;
            if (indexed)
                if (auto *mapped = mappedArgument(o, idx))
                    *mapped = value;
            return;
        }
        break;
    }
    if (!o->extensible) {
        if (strict)
            error("TypeError", "object is not extensible");
        return;
    }
    if (indexed) {
        if (o->flavor == Flavor::Array && idx >= o->length) {
            auto attr = o->properties().fields.find("length");
            if (attr != o->properties().fields.end() && !attr->second.writable) {
                if (strict)
                    error("TypeError", lengthFailure(program.quickJSCompatibility));
                return;
            }
        }
        element(o, idx, value);
        return;
    }
    o->define(k, value);
}
namespace {
void clearElement(Object *object, uint32_t index, AllocationBudget &budget, bool compatibility) {
    auto &elements = object->elements;
    if (index >= elements.size())
        return;
    if (compatibility && object->flavor == Flavor::Array && !object->indexedFields) {
        // Deleting the last packed index shortens only the backing store.
        // Deleting an interior index switches subsequent writes to ordinary lookup.
        if (index + 1 == elements.size()) {
            elements.pop_back(budget);
            return;
        }
        if (!elements[index].is(Tag::Empty))
            object->indexedFields = true;
    }
    elements.edit(budget)[index] = Value::empty();
}
} // namespace
bool Machine::eraseIndex(Value base, Value key, bool strict) {
    if (base.is(Tag::Object) && key.is(Tag::Number)) {
        const auto index = key.asNumber();
        if (index >= 0 && index < UINT32_MAX && std::trunc(index) == index) {
            auto *object = base.object();
            if (object->shape()) {
                char digits[10];
                const auto end = std::to_chars(digits, digits + sizeof(digits), uint32_t(index)).ptr;
                const auto offset = object->shape()->find(std::string_view(digits, size_t(end - digits)));
                if ((offset < 0 || object->shape()->configurable(unsigned(offset))) && eraseShaped(object, offset))
                    return true;
            } else if (object->flavor == Flavor::Array && !object->dictionary()) {
                clearElement(object, uint32_t(index), heap.allocationBudget(), program.quickJSCompatibility);
                return true;
            }
        }
    }
    return erase(base, propertyKey(key), strict);
}
bool Machine::erase(Value base, const std::string &k, bool strict, int keyId) {
    if (base.nullish())
        error("TypeError", program.quickJSCompatibility ? "cannot convert to object" : "cannot delete property");
    uint32_t i;
    if (!base.is(Tag::Object)) {
        bool fixed =
            base.is(Tag::String) && (k == "length" || (indexOf(k, i) && i < base.stringCell()->length));
        if (fixed && strict)
            error("TypeError", deletionFailure(program.quickJSCompatibility, "cannot delete property"));
        return !fixed;
    }
    auto *o = base.object();
    if (o->flavor == Flavor::Proxy) {
        bool removed = proxyDelete(o, k);
        if (!removed && strict)
            error("TypeError", deletionFailure(program.quickJSCompatibility, "proxy rejected deletion"));
        return removed;
    }
    if (o->shape()) {
        const auto offset = keyId >= 0 ? shapedOffset(o->shape(), keyId) : o->shape()->find(k);
        if (offset >= 0 && !o->shape()->configurable(unsigned(offset))) {
            if (strict)
                error("TypeError", deletionFailure(program.quickJSCompatibility, "cannot delete property"));
            return false;
        }
        if (eraseShaped(o, offset))
            return true;
    }
    if (o->flavor == Flavor::ModuleNamespace && static_cast<ModuleNamespace *>(o)->find(*this, k)) {
        if (strict)
            error("TypeError", "cannot delete a module export");
        return false;
    }
    if (o->fixedStringProperty(k)) {
        if (strict)
            error("TypeError", deletionFailure(program.quickJSCompatibility, "cannot delete string property"));
        return false;
    }
    if (payloadIf<ViewObject>(o) && numericIndex(k, i)) {
        if (i >= payload<ViewObject>(o).length())
            return true;
        if (strict)
            error("TypeError", deletionFailure(program.quickJSCompatibility, "cannot delete view index"));
        return false;
    }
    if (o->indexed() && !o->properties().fields.contains(k) && indexOf(k, i)) {
        if (i < argumentMap(o).size())
            argumentMap(o)[i] = -1;
        clearElement(o, i, heap.allocationBudget(), program.quickJSCompatibility);
        o->eraseSparse(i);
        return true;
    }
    auto it = o->properties().fields.find(k);
    if ((k == "length" && o->flavor == Flavor::Array) ||
        (it != o->properties().fields.end() && !it->second.configurable)) {
        if (strict)
            error("TypeError", deletionFailure(program.quickJSCompatibility, "cannot delete property"));
        return false;
    }
    if (it != o->properties().fields.end()) {
        auto &dict = *o->dictionary();
        // The descriptor cache belongs to the realm of the deleted property.
        if (dict.initializers) {
            auto &owner = *dict.initializers->realm;
            if (owner.global == o)
                std::fill(owner.globalCache.begin(), owner.globalCache.end(), nullptr);
        }
        dict.erase(it);
    }
    return true;
}
bool Machine::advanceEnumeration(Object *iterator, Value &value) {
    auto &state = payload<IteratorObject>(iterator);
    auto &enumeration = *state.enumeration;
    const bool compat = program.quickJSCompatibility;
    while (auto *object = enumeration.current) {
        if (!enumeration.loaded) {
            enumeration.names = keys(object, false);
            if (compat) {
                // QuickJS snapshots enumerability once per prototype level.
                // Even a key hidden by a descriptor trap shadows its parent.
                std::erase_if(enumeration.names, [&](const auto &name) {
                    const bool enumerable = enumerableOwn(object, name);
                    return !enumeration.visited.insert(name).second || !enumerable;
                });
            }
            enumeration.loaded = true;
            state.cursor = 0;
        }
        while (state.cursor < enumeration.names.size()) {
            const auto &name = enumeration.names[state.cursor++];
            if (compat) {
                if (!hasOwnProperty(object, name))
                    continue;
            } else {
                if (enumeration.visited.contains(name))
                    continue;
                const auto descriptor = ownDescriptor(object, name);
                if (!descriptor)
                    continue;
                enumeration.visited.insert(name);
                if (!descriptor->enumerable)
                    continue;
            }
            value = text(name);
            return true;
        }
        if (compat && object == state.target.object()) {
            // The preliminary check for inherited enumerable strings is
            // observable through getPrototypeOf, ownKeys and descriptor traps.
            auto *parent = getPrototype(object);
            while (parent && keys(parent).empty())
                parent = getPrototype(parent);
            if (!parent) {
                enumeration.current = nullptr;
                return false;
            }
        }
        enumeration.current = getPrototype(object);
        enumeration.loaded = false;
    }
    return false;
}

bool Machine::enumerableOwn(Object *o, const std::string &k) {
    if (o->flavor == Flavor::Proxy) {
        auto descriptor = proxyOwnDescriptor(o, k);
        return descriptor && descriptor->enumerable;
    }
    if (o->fixedStringProperty(k))
        return k != "length";
    if (const auto *shape = o->shape()) {
        int offset = shape->find(k);
        return offset >= 0 && shape->enumerable(unsigned(offset));
    }
    auto field = o->properties().fields.find(k);
    if (field != o->properties().fields.end())
        return field->second.enumerable;
    return !(o->flavor == Flavor::Array && k == "length") && own(o, k).tag() != Tag::Empty;
}
std::vector<std::string> Machine::keys(Object *o, bool enumerableOnly, bool includeSymbols) {
    if (o->flavor == Flavor::ModuleNamespace) {
        std::vector<std::string> keys;
        auto &space = *static_cast<ModuleNamespace *>(o);
        for (const auto &[key, binding] : space.exportKeys(*this)) {
            if (enumerableOnly) {
                if (space.ordinaryKey(key))
                    continue;
                own(o, key);
            }
            keys.push_back(key);
        }
        if (includeSymbols && !enumerableOnly)
            keys.push_back(propertyKey(tagSymbol));
        return keys;
    }
    if (o->flavor == Flavor::Proxy) {
        auto names = proxyKeys(o);
        std::erase_if(names, [&](const auto &key) {
            return (!includeSymbols && !key.empty() && uint8_t(key.front()) == 255) ||
                   (enumerableOnly && !enumerableOwn(o, key));
        });
        return names;
    }
    if (o->shape()) {
        auto names = o->shape()->names(enumerableOnly);
        if (o->shape()->indexed)
            std::stable_sort(names.begin(), names.end(), [](const std::string &a, const std::string &b) {
                uint32_t i, j;
                bool x = indexOf(a, i), y = indexOf(b, j);
                return x && (!y || i < j);
            });
        return names;
    }
    std::vector<uint32_t> indices;
    std::vector<std::string> strings, symbols;
    if (payloadIf<ViewObject>(o))
        for (uint32_t i = 0; i < payload<ViewObject>(o).length(); i++)
            indices.push_back(i);
    if (o->stringBox())
        for (size_t i = 0; i < o->primitiveValue().stringCell()->length; i++)
            indices.push_back(uint32_t(i));
    for (size_t i = 0; i < o->elements.size(); i++)
        if (!o->elements[i].is(Tag::Empty))
            indices.push_back(uint32_t(i));
    for (auto &[i, v] : o->properties().sparseElements())
        indices.push_back(i);
    bool exoticLength = o->stringBox() || o->flavor == Flavor::Array;
    if (exoticLength && !enumerableOnly)
        strings.push_back("length");
    for (auto *node : o->properties().order) {
        const auto &[k, descriptor] = *node;
        if (exoticLength && k == "length")
            continue;
        if (enumerableOnly && !descriptor.enumerable)
            continue;
        if (!k.empty() && uint8_t(k[0]) == 255) {
            if (includeSymbols)
                symbols.push_back(k);
            continue;
        }
        uint32_t i;
        if (indexOf(k, i))
            indices.push_back(i);
        else
            strings.push_back(k);
    }
    std::sort(indices.begin(), indices.end());
    std::vector<std::string> all;
    all.reserve(indices.size() + strings.size() + symbols.size());
    for (auto i : indices)
        all.push_back(std::to_string(i));
    all.insert(all.end(), strings.begin(), strings.end());
    all.insert(all.end(), symbols.begin(), symbols.end());
    return all;
}
} // namespace rockjs
