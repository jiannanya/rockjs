#include "runtime/value_archive.hpp"
#include "rockjs/engine.hpp"
#include "frontend/lexer.hpp"
#include "runtime/typed_array.hpp"
#include "runtime/serializable_fields.hpp"
#include "runtime/value_graph.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>

namespace rockjs {
namespace {
// The rockjs prefix, value archive tag and format version precede the record count.
constexpr std::array signature{
    std::byte{'r'}, std::byte{'o'}, std::byte{'c'}, std::byte{'k'},
    std::byte{'j'}, std::byte{'s'}, std::byte{'V'}, std::byte{1}};
enum class Atom : uint8_t { Undefined, Null, False, True, Number, String, Integer, Reference };
enum class Record : uint8_t { Object, Array, NumericArray, Box, Date, Buffer, View };
// Buffer records use 0 for fixed length and maximum + 1 for resizable storage.
constexpr uint32_t immutableBuffer = UINT32_MAX;
// Only plain compact numbers have exactly the IEEE bits used on the wire.
constexpr bool nativeNumberLayout =
    std::is_same_v<detail::ValueStorage, detail::CompactValue> && std::endian::native == std::endian::little;
static_assert(!nativeNumberLayout || sizeof(Value) == sizeof(uint64_t));

[[noreturn]] void invalidArchive() {
    throw Error("invalid serialized JavaScript value");
}

// IDs index a breadth-first traversal. The table holds only IDs so the
// discovery list also supplies identity when a hash bucket collides.
class ArchiveObjects {
    std::vector<Object *> discovered;
    std::vector<uint32_t> table;

    size_t bucket(std::span<const uint32_t> slots, Object *object) const {
        auto address = reinterpret_cast<uintptr_t>(object) >> 3;
        size_t index = (address ^ (address >> 13)) & (slots.size() - 1);
        while (slots[index] && discovered[slots[index] - 1] != object)
            index = (index + 1) & (slots.size() - 1);
        return index;
    }
    void grow() {
        if (table.size() > table.max_size() / 2)
            throw Error("serialized JavaScript value is too large");
        std::vector<uint32_t> slots(table.empty() ? 16 : table.size() * 2);
        for (size_t i = 0; i < discovered.size(); ++i)
            slots[bucket(slots, discovered[i])] = uint32_t(i + 1);
        table.swap(slots);
    }

  public:
    uint32_t index(Object *object) {
        if (table.empty())
            grow();
        auto slot = bucket(table, object);
        if (table[slot])
            return table[slot] - 1;
        if (discovered.size() == UINT32_MAX)
            throw Error("serialized JavaScript value is too large");
        if (discovered.size() + 1 > table.size() - table.size() / 3) {
            grow();
            slot = bucket(table, object);
        }
        const auto id = uint32_t(discovered.size());
        discovered.push_back(object);
        table[slot] = id + 1;
        return id;
    }
    size_t size() const { return discovered.size(); }
    Object *operator[](size_t index) const { return discovered[index]; }
};

class ArchiveWriter {
    SerializableFields source;
    ArchiveObjects objects;
    std::vector<std::byte> output{signature.begin(), signature.end()};
    std::u16string scratch;

    void writeBytes(std::span<const std::byte> bytes) {
        if (bytes.size() >= 4096) {
            const size_t available = output.max_size() - output.size();
            if (bytes.size() > available)
                throw Error("serialized JavaScript value is too large");
            // Keep room for later record headers after a large payload.
            const auto capacity = output.size() + bytes.size() + std::min<size_t>(128, available - bytes.size());
            if (capacity > output.capacity()) {
                const auto grown = output.capacity() + std::min(output.capacity(), output.max_size() - output.capacity());
                output.reserve(std::max(capacity, grown));
            }
        }
        output.insert(output.end(), bytes.begin(), bytes.end());
    }
    template <class UInt> void word(UInt value) {
        for (unsigned i = 0; i < sizeof(UInt); ++i)
            output.push_back(std::byte(uint8_t(value >> (8 * i))));
    }
    void count(size_t value) {
        if (value > UINT32_MAX)
            throw Error("serialized JavaScript value is too large");
        word(uint32_t(value));
    }
    void text(std::u16string_view value) {
        count(value.size());
        if constexpr (sizeof(char16_t) == 2 && std::endian::native == std::endian::little) {
            writeBytes(std::as_bytes(std::span(value)));
        } else {
            for (auto unit : value)
                word(uint16_t(unit));
        }
    }
    void latin(std::string_view bytes) {
        count(bytes.size());
        for (unsigned char byte : bytes)
            word(uint16_t(byte));
    }
    void key(std::string_view value) {
        if (std::ranges::all_of(value, [](unsigned char byte) { return byte < 128; }))
            latin(value);
        else
            text(utf16(value));
    }
    void number(double value) { word(std::bit_cast<uint64_t>(value)); }
    void atom(Atom type) { word(uint8_t(type)); }
    void record(Record type) { word(uint8_t(type)); }

    void value(Value item) {
        switch (item.tag()) {
        case Tag::Undefined:
        case Tag::Empty:
            return atom(Atom::Undefined);
        case Tag::Null:
            return atom(Atom::Null);
        case Tag::Boolean:
            return atom(item.asBoolean() ? Atom::True : Atom::False);
        case Tag::Number:
            atom(Atom::Number);
            return number(item.asNumber());
        case Tag::String: {
            atom(Atom::String);
            auto *string = item.stringCell();
            if (auto bytes = string->latin1View())
                return latin(*bytes);
            return text(string->view(scratch));
        }
        case Tag::BigInt: {
            atom(Atom::Integer);
            BigInt storage;
            const auto &integer = item.big().get(storage);
            word(uint8_t(integer.negative()));
            count(integer.digits().size());
            for (auto digit : integer.digits())
                word(digit);
            return;
        }
        case Tag::Object:
            atom(Atom::Reference);
            return word(objects.index(item.object()));
        case Tag::Symbol:
            source.reject("InternalError", "unsupported tag (-8)");
        }
        invalidArchive();
    }

    void array(Object *object) {
        const auto dense = source.denseElements(object);
        bool raw = nativeNumberLayout;
        if (dense && dense->size() >= 64 && dense->size() == object->length &&
            std::ranges::all_of(*dense, [&](Value item) {
                if (item.plainNumber())
                    return true;
                raw = false;
                return item.is(Tag::Number);
            })) {
            record(Record::NumericArray);
            count(object->length);
            if (raw)
                writeBytes(std::as_bytes(*dense));
            else
                for (auto item : *dense)
                    number(item.asNumber());
            return;
        }
        record(Record::Array);
        count(object->length);
        uint32_t cursor = 0;
        if (dense) {
            for (auto item : dense->first(std::min<size_t>(dense->size(), object->length))) {
                value(item);
                ++cursor;
            }
        } else {
            source.visitIndexedProperties(object, [&](uint32_t index, Value item) {
                assert(index >= cursor && index < object->length);
                output.insert(output.end(), index - cursor, std::byte(Atom::Undefined));
                value(item);
                cursor = index + 1;
            });
        }
        output.insert(output.end(), object->length - cursor, std::byte(Atom::Undefined));
    }
    void node(Object *object) {
        switch (object->flavor) {
        case Flavor::Plain:
            if (object->primitiveWrapper) {
                const auto primitive = object->primitiveValue();
                if (primitive.is(Tag::Symbol))
                    source.reject("TypeError", "unsupported object class");
                record(Record::Box);
                return value(primitive);
            }
            record(Record::Object);
            source.visitProperties(object, [&](size_t properties) { count(properties); },
                                   [&](const std::string &name, Value item) {
                                       key(name);
                                       value(item);
                                   });
            return;
        case Flavor::Array:
            return array(object);
        case Flavor::Date:
            record(Record::Date);
            return number(payload<DateObject>(object));
        case Flavor::Buffer: {
            const auto &storage = payload<BufferObject>(object);
            if (storage.detached)
                source.reject("TypeError", "detached buffer cannot be sent as a worker message");
            if (storage.shared())
                throw Error("cannot serialize a SharedArrayBuffer");
            const auto contents = storage.local().view();
            record(Record::Buffer);
            word(storage.isImmutable() ? immutableBuffer : storage.growable ? storage.maximum + 1 : 0U);
            count(contents.size());
            return writeBytes(contents);
        }
        case Flavor::Typed: {
            const auto &view = payload<ViewObject>(object);
            record(Record::View);
            word(objects.index(view.buffer));
            word(uint8_t(view.type));
            word(view.offset);
            word(view.tracksLength ? 0U : view.fixedLength);
            word(view.byteEnd);
            return word(uint8_t(view.tracksLength));
        }
        default:
            source.reject("TypeError", "unsupported object class");
        }
    }

  public:
    explicit ArchiveWriter(Machine &machine) : source(machine) {}
    std::vector<std::byte> write(Value root) {
        word(uint32_t(0));
        value(root);
        for (size_t index = 0; index < objects.size(); ++index)
            node(objects[index]);
        const auto records = uint32_t(objects.size());
        for (unsigned i = 0; i < sizeof(records); ++i)
            output[signature.size() + i] = std::byte(uint8_t(records >> (8 * i)));
        return std::move(output);
    }
};

} // namespace

class NativeArchiveReader {
    struct DeferredRecord {
        std::span<const std::byte> contents;
        uint32_t index, count;
    };
    struct MemberTransition {
        Shape *from = nullptr, *to = nullptr;
        std::span<const std::byte> spelling;
    };
    Machine &machine;
    std::span<const std::byte> input;
    const size_t pinBase;
    size_t recordCount = 0, discovered = 0;
    bool started = false, complete = false;
    bool hasForwardReference = false;
    std::vector<DeferredRecord> deferred;
    LookupCache<MemberTransition, 64> transitions;

    std::span<const std::byte> bytes(size_t count) {
        if (count > input.size())
            invalidArchive();
        auto selected = input.first(count);
        input = input.subspan(count);
        return selected;
    }
    template <class UInt> static UInt readWord(std::span<const std::byte> encoded) {
        if constexpr (std::endian::native == std::endian::little) {
            UInt result;
            std::memcpy(&result, encoded.data(), sizeof(result));
            return result;
        } else {
            UInt result = 0;
            for (unsigned i = 0; i < sizeof(UInt); ++i)
                result |= UInt(std::to_integer<uint8_t>(encoded[i])) << (8 * i);
            return result;
        }
    }
    template <class UInt> UInt word() { return readWord<UInt>(bytes(sizeof(UInt))); }
    uint32_t count(size_t minimumWidth) {
        const auto length = word<uint32_t>();
        if (length > input.size() / minimumWidth)
            invalidArchive();
        return length;
    }
    bool flag() {
        const auto result = word<uint8_t>();
        if (result > 1)
            invalidArchive();
        return result != 0;
    }
    std::span<const std::byte> textBytes() { return bytes(size_t(count(sizeof(uint16_t))) * sizeof(uint16_t)); }
    static std::u16string text(std::span<const std::byte> units) {
        std::u16string result(units.size() / 2, u'\0');
        if constexpr (sizeof(char16_t) == 2 && std::endian::native == std::endian::little) {
            if (!units.empty())
                std::memcpy(result.data(), units.data(), units.size());
        } else {
            for (size_t i = 0; i < result.size(); ++i)
                result[i] = readWord<uint16_t>(units.subspan(2 * i, 2));
        }
        return result;
    }
    double number() { return std::bit_cast<double>(word<uint64_t>()); }
    std::span<const std::byte> consumed(std::span<const std::byte> start) const {
        return start.first(start.size() - input.size());
    }
    uint32_t reference(bool replay) {
        const auto index = word<uint32_t>();
        if (!replay) {
            // The writer numbers nodes in discovery order, starting at the root.
            if (index >= recordCount || index > discovered)
                invalidArchive();
            if (index == discovered)
                ++discovered;
            hasForwardReference |= index >= machine.pins.size() - pinBase;
        }
        return index;
    }
    Object *objectAt(size_t index) { return machine.pins[pinBase + index].object(); }
    Value integer(bool replay) {
        const bool negative = flag();
        const auto length = count(sizeof(uint32_t));
        const auto limbs = bytes(size_t(length) * sizeof(uint32_t));
        if (limbs.empty() ? negative : readWord<uint32_t>(limbs.last(4)) == 0)
            invalidArchive();
        if (!replay)
            return {};
        std::array<uint32_t, 4> small;
        std::vector<uint32_t> large;
        if (length > small.size())
            large.resize(length);
        const auto decoded = large.empty() ? std::span(small).first(length) : std::span(large);
        for (size_t i = 0; i < length; ++i)
            decoded[i] = readWord<uint32_t>(limbs.subspan(4 * i, 4));
        return machine.big(BigInt::fromLimbs(decoded, negative));
    }
    Value atom(bool replay, bool boxed = false) {
        auto type = Atom(word<uint8_t>());
        if (boxed && (type == Atom::Undefined || type == Atom::Null || type == Atom::Reference))
            invalidArchive();
        switch (type) {
        case Atom::Undefined: return {};
        case Atom::Null: return Value::null();
        case Atom::False: return Value::boolean(false);
        case Atom::True: return Value::boolean(true);
        case Atom::Number: {
            const auto n = number();
            return replay ? Value::number(n, machine.heap) : Value{};
        }
        case Atom::String: {
            const auto units = textBytes();
            return replay ? machine.string(text(units)) : Value{};
        }
        case Atom::Reference: {
            const auto id = reference(replay);
            return replay ? obj(objectAt(id)) : Value{};
        }
        case Atom::Integer: return integer(replay);
        }
        invalidArchive();
    }
    Object *container(uint32_t index, bool array) {
        const auto length = count(array ? 1 : sizeof(uint32_t) + 1);
        const auto data = input;
        for (uint32_t i = 0; i < length; ++i) {
            if (!array)
                textBytes();
            atom(false);
        }
        auto *target = array ? machine.make(Flavor::Array, machine.arrayProto) : machine.plain(machine.objectProto);
        if (array)
            target->length = length;
        populateOrDefer(target, {consumed(data), index, length});
        return target;
    }
    Object *numericArray() {
        const auto length = count(sizeof(uint64_t));
        if (length < 64)
            invalidArchive();
        auto elements = DenseElements::makeBuffer(length);
        if constexpr (nativeNumberLayout) {
            const auto encoded = bytes(size_t(length) * sizeof(uint64_t));
            std::memcpy(elements.get(), encoded.data(), encoded.size());
            // These are external IEEE bits. Re-encode every word that can
            // overlap an internal tag or a retained integral float.
            for (auto &item : std::span(elements.get(), length)) {
                if (item.plainNumber())
                    continue;
                double raw;
                std::memcpy(&raw, &item, sizeof(raw));
                item = Value::number(raw, machine.heap);
            }
        } else {
            for (uint32_t i = 0; i < length; ++i)
                std::construct_at(elements.get() + i, Value::number(number(), machine.heap));
        }
        auto *target = machine.make(Flavor::Array, machine.arrayProto);
        target->length = length;
        target->elements.adoptBuffer(machine.heap.allocationBudget(), std::move(elements), length);
        return target;
    }
    Object *date() {
        const double date = number();
        if (!std::isnan(date) &&
            (std::abs(date) > 8640000000000000.0 || date != std::trunc(date) || (date == 0 && std::signbit(date))))
            invalidArchive();
        return machine.heap.makeDateObject(machine.intrinsicPrototype(Native::Date), date);
    }
    Object *buffer() {
        const auto maximum = word<uint32_t>();
        const auto length = count(1);
        const bool resizable = maximum && maximum != immutableBuffer;
        if (length > maxBufferBytes || (resizable && (maximum - 1 > maxBufferBytes || maximum - 1 < length)))
            invalidArchive();
        const auto contents = bytes(length);
        machine.globalInitializers.load(IntrinsicFamily::Binary);
        auto *target = machine.createBufferCopy(contents);
        auto &storage = payload<BufferObject>(target);
        if (maximum == immutableBuffer)
            storage.makeImmutable();
        if (resizable) {
            storage.maximum = maximum - 1;
            storage.growable = true;
        }
        return target;
    }
    GraphTypedArray view(bool replay) {
        const auto backing = reference(replay);
        const auto kind = word<uint8_t>();
        if (kind > uint8_t(ElementType::BigU64))
            invalidArchive();
        const auto type = ElementType(kind);
        const auto offset = word<uint32_t>();
        const auto length = word<uint32_t>();
        const auto end = word<uint32_t>();
        const auto tracking = flag();
        const auto width = elementSize(type);
        if (offset % width || (tracking && length) || uint64_t(offset) + uint64_t(length) * width != end)
            invalidArchive();
        return {{backing}, type, offset, length, end, tracking};
    }
    Object *record(uint32_t index) {
        hasForwardReference = false;
        switch (Record(word<uint8_t>())) {
        case Record::Object: return container(index, false);
        case Record::Array: return container(index, true);
        case Record::NumericArray: return numericArray();
        case Record::Box: return machine.toObject(atom(true, true));
        case Record::Date: return date();
        case Record::Buffer: return buffer();
        case Record::View: {
            const auto data = input;
            auto descriptor = view(false);
            machine.globalInitializers.load(IntrinsicFamily(unsigned(IntrinsicFamily::TypedI8) +
                                                             unsigned(descriptor.type)));
            auto *target = machine.make(Flavor::Typed, machine.typedProtos[unsigned(descriptor.type)]);
            populateOrDefer(target, {consumed(data), index, 0});
            return target;
        }
        }
        invalidArchive();
    }
    void member(Object *target) {
        const auto spelling = textBytes();
        auto *shape = target->shape();
        MemberTransition *entry = nullptr;
        if (shape) {
            uint64_t head = 0;
            if (!spelling.empty())
                std::memcpy(&head, spelling.data(), std::min(spelling.size(), sizeof(head)));
            entry = &transitions[(reinterpret_cast<uintptr_t>(shape) >> 4) ^ head ^ (head >> 16) ^
                                 spelling.size()];
            if (entry->from == shape && std::ranges::equal(spelling, entry->spelling)) {
                const auto value = atom(true);
                target->elements.push_back(machine.heap.allocationBudget(), value);
                target->setShape(entry->to);
                target->indexedFields = entry->to->indexed;
                return;
            }
        }
        const auto name = utf8(text(spelling));
        if (machine.ownDescriptor(target, name))
            invalidArchive();
        target->define(name, atom(true));
        if (entry && target->shape())
            *entry = {shape, target->shape(), spelling};
    }
    void populateOrDefer(Object *target, const DeferredRecord &item) {
        if (hasForwardReference) {
            deferred.push_back(item);
        } else {
            const auto tail = input;
            input = item.contents;
            populate(target, item.count);
            input = tail;
        }
    }
    void populate(Object *target, uint32_t count) {
        switch (target->flavor) {
        case Flavor::Plain:
            for (uint32_t i = 0; i < count; ++i)
                member(target);
            break;
        case Flavor::Array: {
            auto elements = target->elements.overwrite(machine.heap.allocationBudget(), count);
            for (auto &element : elements) {
                const auto value = atom(true);
                element = value.is(Tag::Undefined) ? Value::empty() : value;
            }
            break;
        }
        case Flavor::Typed: {
            const auto descriptor = view(true);
            auto *backing = objectAt(descriptor.buffer.index);
            if (backing->flavor != Flavor::Buffer)
                invalidArchive();
            const auto &storage = payload<BufferObject>(backing);
            if ((descriptor.tracksLength && !storage.growable) || descriptor.byteEnd > storage.maximum)
                invalidArchive();
            auto &restored = payload<ViewObject>(target);
            restored = {backing, descriptor.type, descriptor.offset, descriptor.length, descriptor.byteEnd,
                        descriptor.tracksLength};
            target->length = restored.length();
            break;
        }
        default: invalidArchive();
        }
        assert(input.empty());
    }

  public:
    NativeArchiveReader(Machine &vm, std::span<const std::byte> bytes)
        : machine(vm), input(bytes), pinBase(vm.pins.size()) {}
    ~NativeArchiveReader() {
        if (started && !complete)
            machine.heap.requestCollection();
        machine.pins.resize(pinBase);
    }
    Value read() {
        if (!std::ranges::equal(bytes(signature.size()), signature))
            invalidArchive();
        recordCount = count(6);
        const auto rootStart = input;
        atom(false);
        const auto root = consumed(rootStart);
        machine.pins.reserve(pinBase + recordCount);
        started = true;
        for (uint32_t index = 0; index < recordCount; ++index) {
            if (index >= discovered)
                invalidArchive();
            auto *target = record(index);
            machine.pins.push_back(obj(target));
        }
        if (!input.empty())
            invalidArchive();
        for (const auto &item : deferred) {
            input = item.contents;
            populate(objectAt(item.index), item.count);
        }
        input = root;
        const auto value = atom(true);
        complete = true;
        return value;
    }
};

std::vector<std::byte> Machine::writeValueArchive(Value value) {
    return ArchiveWriter(*this).write(value);
}
Value readValueArchive(Machine &machine, std::span<const std::byte> input) {
    return NativeArchiveReader(machine, input).read();
}
} // namespace rockjs
