#include "runtime/binary_json.hpp"
#include "rockjs/engine.hpp"
#include "frontend/lexer.hpp"
#include "platform/stack_budget.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/typed_array.hpp"
#include "runtime/serializable_fields.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace rockjs {
namespace {
// The value subset of Binary JSON v5, with object references and little-endian
// numeric fields. This codec does not process instructions or native handles.
constexpr uint8_t version = 5;
constexpr unsigned maxNesting = 512;
enum class Type : uint8_t {
    Null = 1, Undefined = 2, False = 3, True = 4, Int32 = 5, Double = 6, String = 7,
    Object = 8, Array = 9, BigInt = 10, View = 14, Buffer = 15, Date = 17, Box = 18, Reference = 19
};
constexpr std::array viewTypes{ElementType::Clamped, ElementType::I8, ElementType::U8, ElementType::I16,
                               ElementType::U16, ElementType::I32, ElementType::U32, ElementType::BigI64,
                               ElementType::BigU64, ElementType::F16, ElementType::F32, ElementType::F64};

[[noreturn]] void invalid() {
    throw Error("invalid Binary JSON value");
}

class Nesting {
    StackBudget stack;
    const unsigned interval = stack.probeDepth() ? 8 : 1;

  public:
    bool exhausted(unsigned depth) {
        return depth >= maxNesting ||
               (depth % interval == 0 && stack.threadHeadroom() == StackBudget::Headroom::Exhausted);
    }
};

class Output {
    static std::optional<uint32_t> compactNumber(double value) {
        if (value < INT32_MIN || value > INT32_MAX || std::trunc(value) != value ||
            (value == 0 && std::signbit(value)))
            return {};
        const auto word = uint32_t(int32_t(value));
        return (word << 1) ^ (0U - (word >> 31));
    }
    void reserveAppend(size_t amount) {
        const auto available = data.max_size() - data.size();
        if (amount > available)
            throw Error("Binary JSON value is too large");
        // Leave room for following records and the header before copying a payload.
        const auto required = data.size() + amount + std::min<size_t>(128, available - amount);
        if (required > data.capacity()) {
            const auto grown = data.capacity() + std::min(data.capacity(), data.max_size() - data.capacity());
            data.reserve(std::max(required, grown));
        }
    }

  public:
    std::vector<std::byte> data;
    void byte(uint8_t value) { data.push_back(std::byte(value)); }
    void type(Type tag) { byte(uint8_t(tag)); }
    void count(size_t value) {
        if (value > UINT32_MAX)
            throw Error("Binary JSON value is too large");
        while (value >= 128) {
            byte(uint8_t(value) | 128);
            value >>= 7;
        }
        byte(uint8_t(value));
    }
    template <class UInt> void word(UInt value) {
        if constexpr (std::endian::native == std::endian::little) {
            bytes(std::as_bytes(std::span(&value, 1)));
        } else {
            for (unsigned i = 0; i < sizeof(UInt); ++i)
                byte(uint8_t(value >> (8 * i)));
        }
    }
    void bytes(std::span<const std::byte> values) {
        if (values.empty())
            return;
        const auto available = data.max_size() - data.size();
        if (values.size() > available)
            throw Error("Binary JSON value is too large");
        if (values.size() >= 4096)
            reserveAppend(values.size());
        data.insert(data.end(), values.begin(), values.end());
    }
    void string(std::string_view value) {
        if (value.size() > UINT32_MAX / 2)
            throw Error("Binary JSON string is too large");
        count(value.size() * 2);
        bytes(std::as_bytes(std::span(value)));
    }
    void string(std::u16string_view value) {
        if (value.size() > UINT32_MAX / 2)
            throw Error("Binary JSON string is too large");
        const bool wide = std::ranges::any_of(value, [](char16_t unit) { return unit > UINT8_MAX; });
        count(value.size() * 2 + wide);
        if (wide) {
            if constexpr (std::endian::native == std::endian::little && sizeof(char16_t) == 2) {
                bytes(std::as_bytes(std::span(value)));
            } else {
                for (auto unit : value)
                    word(uint16_t(unit));
            }
        } else {
            const auto start = data.size();
            if (value.size() > data.max_size() - start)
                throw Error("Binary JSON string is too large");
            data.resize(start + value.size());
            std::transform(value.begin(), value.end(), data.begin() + start,
                           [](char16_t unit) { return std::byte(uint8_t(unit)); });
        }
    }
    void reserveNumericElements(std::span<const Value> values) {
        if (values.size() < 4096)
            return;
        const auto available = data.max_size() - data.size();
        size_t size = 0;
        for (const auto value : values) {
            if (!value.is(Tag::Number))
                return;
            const auto compact = compactNumber(value.asNumber());
            const auto width = compact ? 2 + (std::max(1u, unsigned(std::bit_width(*compact))) - 1) / 7 : 9;
            if (width > available - size)
                throw Error("Binary JSON value is too large");
            size += width;
        }
        reserveAppend(size);
    }
    void number(double value) {
        if (const auto compact = compactNumber(value)) {
            type(Type::Int32);
            count(*compact);
        } else {
            type(Type::Double);
            word(std::bit_cast<uint64_t>(value));
        }
    }
    void integer(const BigInt &value) {
        type(Type::BigInt);
        const auto limbs = value.digits();
        if (limbs.empty()) {
            count(0);
            return;
        }
        const auto bits = value.bits();
        size_t length = (bits - 1) / 8 + 1;
        // A negative power of two fits exactly in a signed field of this width.
        if (!(bits % 8) && (!value.negative() || !std::has_single_bit(limbs.back()) ||
                            std::ranges::any_of(limbs.first(limbs.size() - 1), [](uint32_t limb) { return limb != 0; })))
            ++length;
        count(length);
        unsigned carry = value.negative();
        for (size_t i = 0; i < length; ++i) {
            const auto word = i / 4 < limbs.size() ? limbs[i / 4] : 0;
            auto unit = unsigned(uint8_t(word >> ((i % 4) * 8)));
            if (value.negative()) {
                unit = (unit ^ 255U) + carry;
                carry = unit >> 8;
            }
            byte(uint8_t(unit));
        }
    }
};

class Writer {
    SerializableFields &source;
    const bool references;
    Output body, atomData;
    std::unordered_map<std::string, uint32_t> atoms;
    std::unordered_map<const Object *, uint32_t> objects;
    std::string narrowScratch;
    std::u16string wideScratch;
    Nesting nesting;
    struct BufferChunk {
        size_t offset;
        std::span<const std::byte> contents;
    };
    std::vector<BufferChunk> buffers;
    size_t deferredBytes = 0;

    void buffer(std::span<const std::byte> bytes) {
        if (bytes.size() < 65536)
            return body.bytes(bytes);
        if (bytes.size() > body.data.max_size() - deferredBytes)
            throw Error("Binary JSON value is too large");
        // The host handle roots local buffers until this write returns. Copy
        // their bytes when the header and atom table have reached final size.
        buffers.push_back({body.data.size(), bytes});
        deferredBytes += bytes.size();
    }
    void appendBody(Output &output) {
        const auto available = output.data.max_size() - output.data.size();
        if (body.data.size() > available || deferredBytes > available - body.data.size())
            throw Error("Binary JSON value is too large");
        output.data.reserve(output.data.size() + body.data.size() + deferredBytes);
        auto append = [&](std::span<const std::byte> bytes) {
            output.data.insert(output.data.end(), bytes.begin(), bytes.end());
        };
        const std::span<const std::byte> encoded(body.data);
        size_t position = 0;
        for (const auto &chunk : buffers) {
            append(encoded.subspan(position, chunk.offset - position));
            append(chunk.contents);
            position = chunk.offset;
        }
        append(encoded.subspan(position));
    }

    void key(const std::string &name) {
        uint32_t index;
        if (indexOf(name, index) && index <= INT32_MAX) {
            body.count((index << 1) | 1);
            return;
        }
        if (atoms.size() >= INT32_MAX)
            throw Error("too many Binary JSON property names");
        auto [position, inserted] = atoms.try_emplace(name, uint32_t(atoms.size() + 1));
        if (inserted)
            atomData.string(utf16(name));
        body.count(position->second << 1);
    }
    void value(Value item, unsigned depth) {
        switch (item.tag()) {
        case Tag::Empty:
        case Tag::Undefined:
            return body.type(Type::Undefined);
        case Tag::Null:
            return body.type(Type::Null);
        case Tag::Boolean:
            return body.type(item.asBoolean() ? Type::True : Type::False);
        case Tag::Number:
            return body.number(item.asNumber());
        case Tag::String: {
            body.type(Type::String);
            auto *text = item.stringCell();
            if (auto narrow = text->latin1View(narrowScratch))
                return body.string(*narrow);
            return body.string(text->view(wideScratch));
        }
        case Tag::BigInt: {
            BigInt scratch;
            return body.integer(item.big().get(scratch));
        }
        case Tag::Object:
            return object(item.object(), depth);
        case Tag::Symbol:
            source.reject("InternalError", "unsupported tag (-8)");
        }
        throw Error("invalid Binary JSON input");
    }
    void array(Object *target, unsigned depth) {
        body.type(Type::Array);
        body.count(target->length);
        uint32_t cursor = 0;
        if (const auto dense = source.denseElements(target)) {
            const auto entries = dense->first(std::min<size_t>(dense->size(), target->length));
            body.reserveNumericElements(entries);
            for (const auto item : entries)
                value(item, depth);
            cursor = uint32_t(entries.size());
        } else {
            source.visitIndexedProperties(target, [&](uint32_t index, Value item) {
                if (index < cursor || index >= target->length)
                    throw Error("invalid Binary JSON array index");
                body.data.insert(body.data.end(), index - cursor, std::byte(Type::Undefined));
                value(item, depth);
                cursor = index + 1;
            });
        }
        body.data.insert(body.data.end(), target->length - cursor, std::byte(Type::Undefined));
    }
    const BufferStorage &bufferFor(Object *target) {
        const auto &storage = payload<BufferObject>(target);
        if (storage.detached)
            source.reject("TypeError", "detached buffer cannot be sent as a worker message");
        return storage;
    }
    void object(Object *target, unsigned depth) {
        auto [entry, inserted] = objects.try_emplace(target, uint32_t(objects.size()));
        if (!inserted) {
            if (!references)
                source.reject("TypeError", "circular reference in Binary JSON");
            body.type(Type::Reference);
            body.count(entry->second);
            return;
        }
        struct ActiveObject {
            decltype(objects) &entries;
            Object *target;
            ~ActiveObject() {
                if (target)
                    entries.erase(target);
            }
        } active{objects, references ? nullptr : target};
        if (nesting.exhausted(depth) || objects.size() > UINT32_MAX)
            throw Error("Binary JSON object nesting is too deep");
        ++depth;
        switch (target->flavor) {
        case Flavor::Plain:
            if (target->primitiveWrapper) {
                auto primitive = target->primitiveValue();
                if (primitive.is(Tag::Symbol))
                    source.reject("TypeError", "unsupported object class");
                body.type(Type::Box);
                return value(primitive, depth);
            }
            body.type(Type::Object);
            source.visitProperties(target, [&](size_t count) { body.count(count); },
                                   [&](const std::string &name, Value item) {
                                       key(name);
                                       value(item, depth);
                                   });
            return;
        case Flavor::Array:
            return array(target, depth);
        case Flavor::Date:
            body.type(Type::Date);
            return body.number(payload<DateObject>(target));
        case Flavor::Buffer: {
            const auto &storage = bufferFor(target);
            if (storage.shared())
                throw Error("cannot serialize a SharedArrayBuffer to Binary JSON");
            if (storage.isImmutable())
                throw Error("cannot serialize an immutable ArrayBuffer to Binary JSON");
            const auto bytes = storage.local().view();
            body.type(Type::Buffer);
            body.count(bytes.size());
            body.count(storage.growable ? storage.maximum : UINT32_MAX);
            return buffer(bytes);
        }
        case Flavor::Typed: {
            const auto &view = payload<ViewObject>(target);
            const auto &storage = bufferFor(view.buffer);
            if (storage.shared() || view.outOfBounds())
                throw Error("Binary JSON requires an in-bounds view of a local ArrayBuffer");
            body.type(Type::View);
            body.byte(uint8_t(std::ranges::find(viewTypes, view.type) - viewTypes.begin()));
            body.count(view.length());
            body.count(view.offset);
            return object(view.buffer, depth);
        }
        default:
            source.reject("TypeError", "unsupported object class");
        }
    }

  public:
    Writer(SerializableFields &snapshot, bool references) : source(snapshot), references(references) {}
    std::vector<std::byte> write(Value root) {
        value(root, 0);
        Output prefix;
        prefix.byte(version);
        prefix.count(atoms.size());
        prefix.bytes(atomData.data);
        if (!buffers.empty()) {
            appendBody(prefix);
            return std::move(prefix.data);
        }
        body.data.insert(body.data.begin(), prefix.data.begin(), prefix.data.end());
        return std::move(body.data);
    }
};
} // namespace

class BinaryJsonReader {
    Machine &machine;
    std::span<const std::byte> input;
    std::vector<std::string> atoms;
    const size_t pinBase;
    const bool references;
    Nesting nesting;
    bool complete = false;
    struct MemberTransition {
        Shape *from = nullptr, *to = nullptr;
        uint32_t key = 0;
    };
    LookupCache<MemberTransition, 64> memberTransitions;

    std::span<const std::byte> bytes(size_t count) {
        if (count > input.size())
            invalid();
        const auto result = input.first(count);
        input = input.subspan(count);
        return result;
    }
    uint8_t byte() { return std::to_integer<uint8_t>(bytes(1).front()); }
    template <class UInt> UInt word() {
        const auto encoded = bytes(sizeof(UInt));
        UInt value = 0;
        for (unsigned i = 0; i < sizeof(UInt); ++i)
            value |= UInt(std::to_integer<uint8_t>(encoded[i])) << (8 * i);
        return value;
    }
    uint32_t count() {
        uint32_t value = 0;
        for (unsigned shift = 0; shift <= 28; shift += 7) {
            const auto unit = byte();
            if (shift == 28 && unit > 15)
                invalid();
            value |= uint32_t(unit & 127) << shift;
            if (!(unit & 128))
                return value;
        }
        invalid();
    }
    uint32_t length(size_t minimumWidth) {
        const auto size = count();
        if (size > input.size() / minimumWidth)
            invalid();
        return size;
    }
    std::u16string string() {
        const auto header = count();
        const auto size = header >> 1;
        const bool wide = header & 1;
        if (size > input.size() / (1 + wide))
            invalid();
        const auto encoded = bytes(size_t(size) * (1 + wide));
        std::u16string text(size, 0);
        if (wide) {
            if constexpr (std::endian::native == std::endian::little && sizeof(char16_t) == 2) {
                if (!encoded.empty())
                    std::memcpy(text.data(), encoded.data(), encoded.size());
            } else {
                for (size_t i = 0; i < size; ++i)
                    text[i] = uint16_t(std::to_integer<uint8_t>(encoded[2 * i])) |
                              uint16_t(std::to_integer<uint8_t>(encoded[2 * i + 1])) << 8;
            }
        } else {
            std::transform(encoded.begin(), encoded.end(), text.begin(),
                           [](std::byte unit) { return std::to_integer<uint8_t>(unit); });
        }
        return text;
    }
    BigInt integer() {
        const auto digits = bytes(count());
        if (digits.empty())
            return BigInt{};
        const bool negative = bool(digits.back() & std::byte{0x80});
        const auto length = (digits.size() - 1) / 4 + 1;
        std::array<uint32_t, 4> small{};
        std::vector<uint32_t> large;
        if (length > small.size())
            large.resize(length);
        auto limbs = large.empty() ? std::span(small).first(length) : std::span(large);
        unsigned carry = negative;
        for (size_t i = 0; i < digits.size(); ++i) {
            auto unit = unsigned(std::to_integer<uint8_t>(digits[i]));
            if (negative) {
                unit = (unit ^ 255U) + carry;
                carry = unit >> 8;
            }
            limbs[i / 4] |= uint32_t(unit & 255) << ((i % 4) * 8);
        }
        return BigInt::fromLimbs(limbs, negative);
    }
    const std::string &key(uint32_t code, std::string &indexed) {
        if (code & 1) {
            indexed = std::to_string(code >> 1);
            return indexed;
        }
        const auto index = code >> 1;
        if (!index || index > atoms.size())
            invalid();
        return atoms[index - 1];
    }
    double number(Type type) {
        if (type == Type::Int32) {
            const auto data = count();
            return std::bit_cast<int32_t>((data >> 1) ^ (0U - (data & 1)));
        }
        if (type == Type::Double)
            return std::bit_cast<double>(word<uint64_t>());
        invalid();
    }
    Value value(unsigned depth) {
        const auto type = Type(byte());
        switch (type) {
        case Type::Undefined: return {};
        case Type::Null: return Value::null();
        case Type::False: return Value::boolean(false);
        case Type::True: return Value::boolean(true);
        case Type::Int32:
        case Type::Double: return Value::number(number(type), machine.heap);
        case Type::String: return machine.string(string());
        case Type::BigInt: return machine.big(integer());
        case Type::Reference: {
            if (!references)
                invalid();
            const auto id = count();
            if (id >= machine.pins.size() - pinBase)
                invalid();
            auto item = machine.pins[pinBase + id];
            if (!item.is(Tag::Object))
                invalid();
            return item;
        }
        case Type::Object:
        case Type::Array:
        case Type::Box:
        case Type::Date:
        case Type::Buffer:
        case Type::View: {
            if (nesting.exhausted(depth))
                invalid();
            const auto slot = machine.pins.size();
            // A wire ID is allocated before its children. Containers publish
            // their identity before reading properties or elements.
            machine.pins.emplace_back();
            auto result = obj(object(type, depth + 1, slot));
            machine.pins[slot] = result;
            return result;
        }
        }
        invalid();
    }
    void member(Object *target, uint32_t code, unsigned depth) {
        auto *shape = target->shape();
        auto *transition = shape ? &memberTransitions[(reinterpret_cast<uintptr_t>(shape) >> 4) ^ code] : nullptr;
        if (transition && transition->from == shape && transition->key == code) {
            // The immutable source shape and wire key establish a new data slot.
            auto *next = transition->to;
            target->elements.push_back(machine.heap.allocationBudget(), value(depth));
            target->setShape(next);
            target->indexedFields = next->indexed;
            return;
        }
        std::string indexed;
        const auto &name = key(code, indexed);
        if (machine.ownDescriptor(target, name))
            invalid();
        target->define(name, value(depth));
        if (transition && target->shape())
            *transition = {shape, target->shape(), code};
    }
    Object *object(Type type, unsigned depth, size_t slot) {
        switch (type) {
        case Type::Object: {
            const auto size = length(2);
            auto *target = machine.plain(machine.objectProto);
            machine.pins[slot] = obj(target);
            for (uint32_t i = 0; i < size; ++i)
                member(target, count(), depth);
            return target;
        }
        case Type::Array: {
            const auto size = length(1);
            auto *target = machine.make(Flavor::Array, machine.arrayProto);
            machine.pins[slot] = obj(target);
            target->length = size;
            auto elements = target->elements.overwrite(machine.heap.allocationBudget(), size);
            for (auto &element : elements)
                element = value(depth);
            return target;
        }
        case Type::Box: {
            auto item = value(depth);
            if (item.is(Tag::Undefined) || item.is(Tag::Null) || item.is(Tag::Object))
                invalid();
            return machine.toObject(item);
        }
        case Type::Date: {
            const auto milliseconds = number(Type(byte()));
            if (!std::isnan(milliseconds) &&
                (std::abs(milliseconds) > 8.64e15 || std::trunc(milliseconds) != milliseconds))
                invalid();
            return machine.heap.makeDateObject(machine.intrinsicPrototype(Native::Date),
                                               milliseconds == 0 ? 0 : milliseconds);
        }
        case Type::Buffer: {
            const auto size = count();
            const auto maximum = count();
            if (size > maxBufferBytes || (maximum != UINT32_MAX && (maximum < size || maximum > maxBufferBytes)))
                invalid();
            const auto data = bytes(size);
            machine.globalInitializers.load(IntrinsicFamily::Binary);
            auto *target = machine.createBufferCopy(data);
            if (maximum != UINT32_MAX) {
                auto &storage = payload<BufferObject>(target);
                storage.maximum = maximum;
                storage.growable = true;
            }
            return target;
        }
        case Type::View: {
            const auto encoding = byte();
            if (encoding >= viewTypes.size())
                invalid();
            const auto size = count(), offset = count();
            const auto element = viewTypes[encoding];
            const auto width = elementSize(element);
            const auto end = uint64_t(offset) + uint64_t(size) * width;
            const auto item = value(depth);
            auto *buffer = item.is(Tag::Object) ? item.object() : nullptr;
            if (!buffer || buffer->flavor != Flavor::Buffer || end > payload<BufferObject>(buffer).size() ||
                offset % width)
                invalid();
            machine.globalInitializers.load(IntrinsicFamily(unsigned(IntrinsicFamily::TypedI8) + unsigned(element)));
            auto *target = machine.make(Flavor::Typed, machine.typedProtos[unsigned(element)]);
            payload<ViewObject>(target) = {buffer, element, offset, size, uint32_t(end), false};
            target->length = size;
            return target;
        }
        default:
            invalid();
        }
    }

  public:
    BinaryJsonReader(Machine &vm, std::span<const std::byte> source, bool references)
        : machine(vm), input(source), pinBase(vm.pins.size()), references(references) {}
    ~BinaryJsonReader() {
        if (!complete && machine.pins.size() != pinBase)
            machine.heap.requestCollection();
        machine.pins.resize(pinBase);
    }
    Value read() {
        if (byte() != version)
            invalid();
        const auto atomCount = length(1);
        atoms.reserve(atomCount);
        for (uint32_t i = 0; i < atomCount; ++i)
            atoms.push_back(utf8(string()));
        const auto result = value(0);
        complete = true;
        return result;
    }
};

std::vector<std::byte> writeBinaryJson(Machine &machine, Value root, bool references) {
    SerializableFields fields(machine);
    return Writer(fields, references).write(root);
}
Value readBinaryJson(Machine &machine, std::span<const std::byte> data, bool references) {
    return BinaryJsonReader(machine, data, references).read();
}
} // namespace rockjs
