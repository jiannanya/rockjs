#include "runtime/value_graph.hpp"
#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <unordered_map>

namespace rockjs {
namespace {
struct PinScope {
    std::vector<Value> &pins;
    const size_t base = pins.size();
    ~PinScope() { pins.resize(base); }
};
} // namespace

ValueGraph Machine::snapshotValue(Value input) {
    PinScope roots{pins};
    ValueGraph message;
    std::unordered_map<Object *, size_t> indices;
    std::vector<Object *> discovered;
    auto objectId = [&](Object *object) {
        auto [position, added] = indices.try_emplace(object, message.records.size());
        if (added) {
            message.records.emplace_back();
            discovered.push_back(object);
            pins.push_back(obj(object));
        }
        return GraphReference{position->second};
    };
    auto encode = [&](Value value) -> GraphValue {
        switch (value.tag()) {
        case Tag::Empty:
        case Tag::Undefined:
            return std::monostate{};
        case Tag::Null:
            return nullptr;
        case Tag::Boolean:
            return value.asBoolean();
        case Tag::Number:
            return value.asNumber();
        case Tag::String:
            message.copies.extend(size_t(value.stringCell()->length) * sizeof(char16_t));
            return std::u16string(value.string());
        case Tag::BigInt:
            return value.big().copy();
        case Tag::Object:
            return objectId(value.object());
        case Tag::Symbol:
            error("InternalError", "unsupported tag (-8)");
        }
        error("TypeError", "invalid worker message value");
    };
    auto dataValue = [&](Object *object, const std::string &name) {
        const auto property = ownDescriptor(object, name);
        if (!property)
            return Value{};
        if (property->isAccessor())
            error("TypeError", "only value properties are supported");
        return property->data();
    };
    auto encodeArray = [&](Object *object) -> GraphRecord {
        GraphArray result{object->length};
        const auto dense = object->elements.view();
        if (!object->indexedFields && object->properties().sparseElements().empty()) {
            // Only self-contained numbers can be copied to another heap.
            if (dense.size() >= 64 && dense.size() == object->length &&
                std::ranges::all_of(dense, [](Value value) { return value.plainNumber(); })) {
                message.copies.extend(dense.size_bytes());
                return GraphNumericArray{DenseElements::copyBuffer(dense), object->length};
            }
            for (size_t i = 0; i < dense.size(); ++i)
                if (!dense[i].is(Tag::Empty) && !dense[i].is(Tag::Undefined))
                    result.elements.emplace_back(uint32_t(i), encode(dense[i]));
        } else {
            for (const auto &name : keys(object, false)) {
                uint32_t i;
                if (indexOf(name, i)) {
                    auto value = dataValue(object, name);
                    if (!value.is(Tag::Undefined))
                        result.elements.emplace_back(i, encode(value));
                }
            }
        }
        return result;
    };
    auto encodeObject = [&](Object *object) -> GraphRecord {
        switch (object->flavor) {
        case Flavor::Plain: {
            if (object->primitiveWrapper) {
                auto primitive = object->primitiveValue();
                if (primitive.is(Tag::Symbol))
                    error("TypeError", "unsupported object class");
                return GraphBox{encode(primitive)};
            }
            GraphObject result;
            for (const auto &name : keys(object))
                result.properties.emplace_back(name, encode(dataValue(object, name)));
            return result;
        }
        case Flavor::Array:
            return encodeArray(object);
        case Flavor::Date:
            return GraphDate{payload<DateObject>(object)};
        case Flavor::Buffer: {
            const auto &source = payload<BufferObject>(object);
            if (source.detached)
                error("TypeError", "detached buffer cannot be sent as a worker message");
            if (source.shared())
                return GraphSharedBuffer{source.sharedBacking()};
            auto bytes = source.local().view();
            message.copies.extend(bytes.size());
            return GraphBuffer{{bytes.begin(), bytes.end()},
                                source.growable ? std::optional{source.maximum} : std::nullopt, source.isImmutable()};
        }
        case Flavor::Typed: {
            const auto &view = payload<ViewObject>(object);
            return GraphTypedArray{objectId(view.buffer), view.type, view.offset, view.fixedLength, view.byteEnd,
                                    view.tracksLength};
        }
        default:
            error("TypeError", "unsupported object class");
        }
    };
    message.data = encode(input);
    for (size_t i = 0; i < discovered.size(); ++i) {
        auto object = encodeObject(discovered[i]);
        message.records[i] = std::move(object);
    }
    return message;
}

Value Machine::restoreValue(ValueGraph message) {
    message.copies.refund();
    PinScope roots{pins};
    std::vector<Object *> allocated;
    allocated.reserve(message.records.size());
    auto objectAt = [&](GraphReference id) { return allocated[id.index]; };
    auto decode = [&](GraphValue &value) {
        return std::visit([&](auto &data) -> Value {
            using Data = std::decay_t<decltype(data)>;
            if constexpr (std::is_same_v<Data, std::monostate>)
                return {};
            else if constexpr (std::is_same_v<Data, std::nullptr_t>)
                return Value::null();
            else if constexpr (std::is_same_v<Data, bool>)
                return Value::boolean(data);
            else if constexpr (std::is_same_v<Data, double>)
                return Value::number(data, heap);
            else if constexpr (std::is_same_v<Data, std::u16string>)
                return string(std::move(data));
            else if constexpr (std::is_same_v<Data, BigInt>)
                return big(std::move(data));
            else
                return obj(objectAt(data));
        }, value);
    };
    auto allocate = [&](auto &data) -> Object * {
        using Record = std::decay_t<decltype(data)>;
        if constexpr (std::is_same_v<Record, GraphObject>) {
            return plain(objectProto);
        } else if constexpr (std::is_same_v<Record, GraphArray>) {
            auto *target = make(Flavor::Array, arrayProto);
            target->length = data.length;
            target->elements.resize(heap.allocationBudget(), data.length);
            return target;
        } else if constexpr (std::is_same_v<Record, GraphNumericArray>) {
            auto *target = make(Flavor::Array, arrayProto);
            target->length = data.length;
            target->elements.adoptBuffer(heap.allocationBudget(), std::move(data.elements), data.length);
            return target;
        } else if constexpr (std::is_same_v<Record, GraphBox>) {
            return toObject(decode(data.primitive));
        } else if constexpr (std::is_same_v<Record, GraphDate>) {
            return heap.makeDateObject(intrinsicPrototype(Native::Date), data.milliseconds);
        } else if constexpr (std::is_same_v<Record, GraphBuffer>) {
            globalInitializers.load(IntrinsicFamily::Binary);
            auto *buffer = createBuffer(std::move(data.bytes));
            auto &storage = payload<BufferObject>(buffer);
            if (data.immutable)
                storage.makeImmutable();
            if (data.maximum) {
                storage.maximum = *data.maximum;
                storage.growable = true;
            }
            return buffer;
        } else if constexpr (std::is_same_v<Record, GraphSharedBuffer>) {
            globalInitializers.load(IntrinsicFamily::SharedBuffers);
            auto *buffer = make(Flavor::Buffer, sharedBufferProto);
            auto &storage = payload<BufferObject>(buffer);
            storage.attach(std::move(data.storage));
            buffer->length = uint32_t(storage.size());
            return buffer;
        } else {
            globalInitializers.load(IntrinsicFamily(unsigned(IntrinsicFamily::TypedI8) + unsigned(data.type)));
            return make(Flavor::Typed, typedProtos[unsigned(data.type)]);
        }
    };
    for (auto &record : message.records) {
        auto *object = std::visit(allocate, record);
        allocated.push_back(object);
        pins.push_back(obj(object));
    }

    for (size_t i = 0; i < message.records.size(); ++i) {
        auto *target = objectAt({i});
        std::visit([&](auto &data) {
            using Record = std::decay_t<decltype(data)>;
            if constexpr (std::is_same_v<Record, GraphObject>) {
                for (auto &[name, value] : data.properties)
                    target->define(name, decode(value));
            } else if constexpr (std::is_same_v<Record, GraphArray>) {
                auto elements = target->elements.edit(heap.allocationBudget());
                for (auto &[index, value] : data.elements)
                    elements[index] = decode(value);
            } else if constexpr (std::is_same_v<Record, GraphTypedArray>) {
                payload<ViewObject>(target) = {objectAt(data.buffer), data.type, data.offset, data.length,
                                               data.byteEnd, data.tracksLength};
                target->length = payload<ViewObject>(target).length();
            }
        }, message.records[i]);
    }
    return decode(message.data);
}
} // namespace rockjs
