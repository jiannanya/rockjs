#include "frontend/lexer.hpp"
#include "runtime/collection.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/typed_array.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
namespace rockjs {
uint64_t detail::CompactValue::encodeNaN(uint64_t raw, Heap &heap) {
    // Widened float16/32 values have zero low bits. Binary64 producers
    // often put an integer payload in the low word and leave a zero gap.
    if (!(raw & 0xff))
        return highPayload | ((raw >> 8) & fractionMask);
    if (!(raw & (UINT64_C(0xff) << 32)))
        return splitPayload | ((raw >> 8) & (fractionMask & ~UINT64_C(0xffffffff))) | uint32_t(raw);
    auto *word = heap.makeIntegerWord(std::bit_cast<int64_t>(raw));
    const auto address = reinterpret_cast<uintptr_t>(word);
    static_assert(alignof(WordInteger) >= 8);
    assert(address <= payloadMask);
    return storedPayload | (address >> 3);
}

double detail::CompactValue::decodeNaN() const {
    if (storedNaN())
        return std::bit_cast<double>(nanWord()->value);
    const auto fraction = bits & fractionMask;
    const auto raw = bits < splitPayload ? fraction << 8 : ((fraction >> 32) << 40) | uint32_t(fraction);
    return std::bit_cast<double>(negativeInfinity | raw);
}

bool Marker::mark(Cell *cell) {
    if (!cell || cell->marked)
        return false;
    cell->marked = true;
    work.push_back(cell);
    return true;
}
bool Marker::mark(String *string) {
    if (!string || !StringArena::mark(string))
        return false;
    if (string->hasChildren())
        stringWork.push_back(string);
    return true;
}
bool Marker::markReference(Value value) {
    if (value.is(Tag::Object))
        return mark(value.cell());
    if (value.is(Tag::Number))
        return WordIntegerArena::mark(value.storedNumber());
    if (value.is(Tag::String))
        return mark(value.stringCell());
    if (value.is(Tag::BigInt)) {
        assert(!value.isInlineBigInt());
        switch (value.integerStorage()) {
        case IntegerStorage::Word:
            return WordIntegerArena::mark(value.wordInteger());
        case IntegerStorage::FourLimbs:
            return !std::exchange(value.fourLimbInteger()->marked, true);
        case IntegerStorage::NineLimbs:
            return !std::exchange(value.nineLimbInteger()->marked, true);
        case IntegerStorage::General:
            return !std::exchange(value.integer()->marked, true);
        }
    }
    auto *symbol = value.cell();
    if (std::exchange(symbol->marked, true))
        return false;
    if (ephemerons) [[unlikely]]
        work.push_back(symbol);
    return true;
}
void Marker::drain() {
    for (;;) {
        while (!work.empty()) {
            auto *cell = work.back();
            work.pop_back();
            if (ephemerons) [[unlikely]]
                markEphemeronValues(cell);
            cell->trace(*this);
        }
        while (!stringWork.empty()) {
            auto *string = stringWork.back();
            stringWork.pop_back();
            string->trace(*this);
        }
        if (valueRanges.empty())
            return;
        auto &range = valueRanges.back();
        auto batch = range.first(std::min(range.size(), rangeBatch));
        range = range.subspan(batch.size());
        if (range.empty())
            valueRanges.pop_back();
        // Pick a traversal order per batch. Primitive runs need just
        // the reference-tag test. Both paths accept mixed values.
        if (!batch.front().is(Tag::Object)) {
            // Mixed boolean/null/undefined runs also have no edges.
            // Test the complete representation, including stored NaNs,
            // before skipping a block. Keep the simpler numeric scan hot.
            if (!batch.front().plainNumber() && !batch.front().needsTracing()) {
                while (batch.size() >= 8) {
                    bool traced = false;
                    for (unsigned i = 0; i < 8; ++i)
                        traced |= batch[i].needsTracing();
                    if (traced)
                        break;
                    batch = batch.subspan(8);
                }
            }
            // Test complete runs of plain numbers together. A retained
            // numeric encoding or a reference still needs scalar marking.
            while (batch.size() >= 8) {
                bool numbers = true;
                for (unsigned i = 0; i < 8; ++i)
                    numbers &= batch[i].plainNumber();
                if (!numbers)
                    break;
                batch = batch.subspan(8);
            }
            for (auto value : batch)
                mark(value);
            continue;
        }
        // Trace direct children in storage order. Their outgoing edges
        // still use the work lists, bounding both stack and queue growth.
        for (auto value : batch) {
            if (!value.is(Tag::Object)) {
                mark(value);
                continue;
            }
            auto *cell = value.cell();
            if (cell->marked)
                continue;
            cell->marked = true;
            if (ephemerons) [[unlikely]]
                markEphemeronValues(cell);
            cell->trace(*this);
        }
    }
}
Heap::Heap()
    : objects(&firstPages), strings(&firstPages), integerWords(&firstPages), integerFourLimbs(&firstPages),
      integerNineLimbs(&firstPages), integers(&firstPages), regexps(&firstPages), regexpMatches(&firstPages),
      detailedRegExpMatches(&firstPages), functions(&firstPages), dates(&firstPages), views(&firstPages),
      symbols(&firstPages), pairedEnvironments(&firstPages), fourSlotEnvironments(&firstPages) {
    if (auto *account = budget.account())
        firstPages.setResource(account);
}
void Heap::retainCell(std::unique_ptr<Cell> cell, size_t bytes) {
    if (auto *account = budget.account()) [[unlikely]] {
        Reservation charge(account, bytes);
        if (cells.size() == cells.capacity())
            cells.reserve(std::max<size_t>(8, cells.size() * 2));
        cellCharges.push_back(bytes);
        charge.commit();
    }
    cells.push_back(std::move(cell));
}
std::u16string Symbol::descriptiveString() const {
    std::u16string text = u"Symbol(";
    text += description();
    text += u')';
    return text;
}
Symbol *Heap::makeSymbol(std::u16string description, size_t index) {
    auto *symbol = symbols.make(std::move(description), index);
    budget.chargeCell(sizeof(Symbol));
    return symbol;
}
Symbol *Heap::makeWellKnownSymbol(std::u16string_view description, size_t index) {
    auto *symbol = symbols.make(Symbol::StaticDescription{description}, index);
    budget.chargeCell(sizeof(Symbol));
    return symbol;
}
Env *Heap::makeEnvironment(Env *parent, int layout, size_t count) {
    if (count == 2) {
        auto *env = pairedEnvironments.make(parent, layout);
        budget.chargeCell(sizeof(EnvWithTwoSlots));
        return env;
    }
    if (count == 3 || count == 4) {
        auto *env = fourSlotEnvironments.make(parent, layout, count);
        budget.chargeCell(sizeof(EnvWithFourSlots));
        return env;
    }
    static_assert(sizeof(Env) % alignof(Value) == 0 && alignof(Env) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);
    static_assert(std::is_trivially_copyable_v<Value>);
    if (count > (SIZE_MAX - sizeof(Env)) / sizeof(Value))
        throw std::bad_array_new_length();
    const auto initial = Value::empty();
    auto *memory = static_cast<std::byte *>(::operator new(sizeof(Env) + count * sizeof(Value)));
    auto *slots = reinterpret_cast<Value *>(memory + sizeof(Env));
    std::uninitialized_fill_n(slots, count, initial);
    std::unique_ptr<Env> cell(::new (memory) Env(parent, layout, {slots, count}));
    auto *env = cell.get();
    retainCell(std::move(cell), sizeof(Env) + count * sizeof(Value));
    budget.chargeCell(sizeof(Env));
    if (allocationTrace) [[unlikely]]
        allocationTrace->allocated(env, sizeof(Env) + count * sizeof(Value));
    return env;
}
String *Heap::accountFlatString(String *cell) {
    budget.chargeCell(sizeof(String));
    // Charge the final representation. Narrowing can make a UTF-16
    // input fit inline, or a transferred buffer can have spare capacity.
    if (auto bytes = cell->ownedBackingBytes())
        budget.chargeStorage(bytes);
    return cell;
}
String *Heap::makeString(std::u16string text) {
    return accountFlatString(strings.make(std::move(text)));
}
String *Heap::makeString(std::u16string_view text) {
    return accountFlatString(strings.make(text));
}
String *Heap::makeString(std::string latin) {
    return accountFlatString(strings.make(std::move(latin)));
}
String *Heap::makeString(std::string_view latin) {
    return accountFlatString(strings.make(latin));
}
String *Heap::makeString(String::ProgramAscii source) {
    auto *cell = strings.make(source);
    budget.chargeCell(sizeof(String));
    return cell;
}
String *Heap::makeString(String *left, String *right) {
    auto *cell = strings.make(left, right);
    budget.chargeCell(sizeof(String));
    return cell;
}
String *Heap::makeString(String *base, size_t start, size_t count) {
    auto *cell = strings.make(base, start, count);
    budget.chargeCell(sizeof(String));
    return cell;
}
String *Heap::makeRepeatedString(String *base, size_t copies) {
    auto *cell = strings.make(base, copies);
    budget.chargeCell(sizeof(String));
    return cell;
}
void Heap::traceAllocations(Output output) {
    assert(!allocationTrace && cells.empty());
    allocationTrace = std::make_unique<AllocationTrace>(output);
    firstPages.setResource(allocationTrace.get());
    budget.setAllocationTrace(allocationTrace.get());
}
void Heap::traceCellRelease(const Cell &cell) const noexcept {
    if (const auto *object = cell.objectForMemoryReport(); object && object->flavor == Flavor::Buffer) {
        const auto &buffer = static_cast<const BufferObject *>(object)->data;
        if (!buffer.shared())
            if (const auto *address = buffer.local().data())
                allocationTrace->released(address);
    }
    allocationTrace->released(&cell);
}
Heap::~Heap() {
    if (auto *account = budget.account()) {
        size_t total = 0;
        for (auto bytes : cellCharges)
            total += bytes;
        account->release(total);
    }
    if (allocationTrace)
        for (const auto &cell : cells)
            traceCellRelease(*cell);
}
WordInteger *Heap::makeIntegerWord(int64_t value) {
    auto *integer = integerWords.make(value);
    budget.chargeCell(sizeof(WordInteger));
    return integer;
}
Value Heap::packInteger(std::span<const uint32_t> digits, bool negative) {
    if (digits.size() <= FourLimbInteger::capacity) {
        auto *integer = integerFourLimbs.make(digits, negative);
        budget.chargeCell(sizeof(FourLimbInteger));
        return Value::packedBigInt(integer);
    }
    auto *integer = integerNineLimbs.make(digits, negative);
    budget.chargeCell(sizeof(NineLimbInteger));
    return Value::packedBigInt(integer);
}
Value Heap::makeInteger(BigInt &&value) {
    const auto digits = value.digits();
    if (digits.size() <= NineLimbInteger::capacity)
        return packInteger(digits, value.negative());
    auto *integer = integers.make(std::move(value));
    budget.chargeCell(sizeof(Integer));
    budget.chargeStorage(integer->value.ownedBytes());
    return Value::heapBigInt(integer);
}
Value Heap::copyInteger(const BigInt &value) {
    const auto digits = value.digits();
    if (digits.size() <= NineLimbInteger::capacity)
        return packInteger(digits, value.negative());
    return makeInteger(BigInt(value));
}
DateObject *Heap::makeDateObject(Object *prototype, double milliseconds) {
    auto *date = dates.make(prototype, milliseconds);
    budget.chargeCell(sizeof(DateObject));
    return date;
}
ViewObject *Heap::makeTypedView(Object *prototype, TypedView data) {
    auto *view = views.make(prototype, data);
    budget.chargeCell(sizeof(ViewObject));
    return view;
}
Object *Heap::makeObject(Flavor flavor, Object *proto, RealmCell *realm) {
    switch (flavor) {
    case Flavor::Native: {
        auto *fn = make<NativeObject>(proto);
        fn->data.realm = realm;
        return fn;
    }
    case Flavor::Function: {
        auto *fn = functions.make(proto);
        budget.chargeCell(sizeof(FunctionObject));
        fn->data.realm = realm;
        return fn;
    }
    case Flavor::Bound:
        return make<BoundObject>(proto);
    case Flavor::Arguments:
        return make<ArgumentsObject>(proto);
    case Flavor::Buffer:
        return make<BufferObject>(proto);
    case Flavor::DataView:
        return make<DataViewObject>(proto);
    case Flavor::Typed:
        return makeTypedView(proto, {});
    case Flavor::Iterator:
        return make<IteratorObject>(proto);
    case Flavor::Collection:
        return make<CollectionObject>(proto, false, false);
    case Flavor::Regex: {
        auto *re = regexps.make(proto);
        budget.chargeCell(sizeof(RegExpObject));
        return re;
    }
    case Flavor::File:
        return make<FileObject>(proto);
    case Flavor::Date:
        return makeDateObject(proto, NAN);
    case Flavor::Plain:
    case Flavor::Error:
    case Flavor::Array: {
        auto *o = objects.make(flavor, proto);
        budget.chargeCell(sizeof(Object));
        return o;
    }
    default:
        return make<Object>(flavor, proto);
    }
}
MatchArray *Heap::makeMatchArray(Object *prototype, Value input, size_t index) {
    auto *result = regexpMatches.make(prototype, input, index);
    budget.chargeCell(sizeof(MatchArray));
    return result;
}
DetailedMatchArray *Heap::makeDetailedMatchArray(Object *prototype, Value input, size_t index) {
    auto *result = detailedRegExpMatches.make(prototype, input, index);
    budget.chargeCell(sizeof(DetailedMatchArray));
    return result;
}
void Heap::sweep() {
    const bool releaseEmpty = budget.collectionRequested();
    size_t liveStrings = strings.sweep(releaseEmpty);
    size_t liveIntegers = integerWords.sweep(releaseEmpty) + integerFourLimbs.sweep(releaseEmpty) +
                          integerNineLimbs.sweep(releaseEmpty) + integers.sweep(releaseEmpty);
    size_t arenaObjects = objects.sweep(releaseEmpty) + views.sweep(releaseEmpty) +
                          regexpMatches.sweep(releaseEmpty) + detailedRegExpMatches.sweep(releaseEmpty);
    size_t liveRegexps = regexps.sweep(releaseEmpty);
    size_t liveFunctions = functions.sweep(releaseEmpty);
    size_t liveDates = dates.sweep(releaseEmpty);
    size_t liveSymbols = symbols.sweep(releaseEmpty);
    size_t liveSmallEnvironments =
        pairedEnvironments.sweep(releaseEmpty) + fourSlotEnvironments.sweep(releaseEmpty);
    if (auto *account = budget.account()) [[unlikely]] {
        size_t kept = 0, reclaimed = 0;
        for (size_t i = 0; i < cells.size(); ++i) {
            if (cells[i]->marked)
                cellCharges[kept++] = cellCharges[i];
            else
                reclaimed += cellCharges[i];
        }
        account->release(reclaimed);
        cellCharges.resize(kept);
    }
    std::erase_if(cells, [&](auto &c) {
        if (!c->marked) {
            if (allocationTrace) [[unlikely]]
                traceCellRelease(*c);
            return true;
        }
        c->marked = false;
        return false;
    });
    budget.reset(cells.size() + arenaObjects + liveStrings + liveIntegers + liveRegexps + liveFunctions +
                     liveDates + liveSmallEnvironments + liveSymbols,
                 liveStrings, arenaObjects);
}
void ObjectEnv::trace(Marker &m) {
    Env::trace(m);
    m.mark(object);
}
void Env::trace(Marker &m) {
    if (dynamic)
        for (auto &[name, v] : *dynamic)
            m.mark(v);
    m.mark(parent);
    for (auto v : slots)
        m.mark(v);
}
void Object::setDictionary(std::unique_ptr<PropertyStorage> properties) {
    assert(properties && !dictionary());
    properties->layout = shape();
    namedProperties = reinterpret_cast<uintptr_t>(properties.release()) | dictionaryTag;
}
void Object::materializeFunctionProperties() {
    auto addMetadata = [](PropertyStorage &properties, Heap &heap, int arity, std::string_view name) {
        properties.insert("length").first = Property(Value::number(arity), false, false);
        properties.insert("name").first = Property(Value::stringReference(heap.makeString(utf16(name))),
                                                      false, false);
    };
    if (flavor == Flavor::Native) {
        auto &state = payload<NativeObject>(this);
        if (state.pendingArity >= 0) {
            auto properties = std::make_unique<PropertyStorage>();
            addMetadata(*properties, state.realm->heap, state.pendingArity, state.initialName);
            setDictionary(std::move(properties));
            state.pendingArity = -1;
        }
        return;
    }
    auto &state = payload<FunctionObject>(this);
    if (!state.propertiesPending)
        return;
    const auto metadata = state.realm->functionMetadata(state.code);
    auto &heap = state.realm->heap;
    auto properties = std::make_unique<PropertyStorage>();
    addMetadata(*properties, heap, metadata.arity, metadata.name);
    if (state.constructible) {
        auto *instanceProto = heap.makeObject(Flavor::Plain, state.realm->objectPrototype);
        instanceProto->define("constructor", obj(this), false);
        auto &entry = properties->insert("prototype").first;
        entry = Property(obj(instanceProto), false, true, false);
        state.prototype = &entry;
    }
    setDictionary(std::move(properties));
    state.propertiesPending = false;
}
std::pair<Property &, bool> PropertyStorage::insert(const std::string &key) {
    auto [node, inserted] = fields.try_emplace(key);
    if (inserted) {
        try {
            order.push_back(&*node);
        } catch (...) {
            fields.erase(node);
            throw;
        }
        ++revision;
    }
    return {node->second, inserted};
}
void PropertyStorage::erase(Fields::const_iterator node) {
    std::erase(order, &*node);
    fields.erase(node);
    ++revision;
}
void PropertyStorage::eraseIndicesFrom(uint32_t first) {
    for (auto &node : order) {
        uint32_t index;
        if (!indexOf(node->first, index) || index < first)
            continue;
        auto entry = fields.find(node->first);
        node = nullptr;
        fields.erase(entry);
    }
    if (std::erase(order, nullptr))
        ++revision;
}
void PropertyStorage::resolveMethod(const std::string &name, Property &field) {
    auto *realm = payload<NativeObject>(methodPrototype).realm;
    auto *fn = realm->heap.make<NativeObject>(methodPrototype);
    fn->data = {field.isAccessor() ? "get " + name : name, field.nativeArity, int(field.nativeMethod) - 1, realm};
    (field.isAccessor() ? field.getter() : field.data()) = obj(fn);
    field.nativeMethod = 0;
}
void Object::materializeRegExpIndex() {
    setDictionary(std::make_unique<PropertyStorage>());
    define("lastIndex", Value::number(payload<RegExpObject>(this).lastIndex), false, true, false);
}
void MatchArray::populateFields(PropertyStorage &expanded) {
    std::array<Value, FieldCount> fields;
    for (size_t i = 0; i < fields.size(); ++i)
        fields[i] = field(Field(i));
    expanded.reserve(std::ranges::count_if(fields, [](Value value) { return !value.is(Tag::Empty); }));
    for (size_t i = 0; i < fields.size(); ++i)
        if (!fields[i].is(Tag::Empty))
            expanded.insert(fieldNames[i]).first = Property(fields[i]);
}
void Object::materializeArrayFields() {
    assert(!dictionary());
    auto expanded = std::make_unique<PropertyStorage>();
    static_cast<DeferredArray &>(*this).populateFields(*expanded);
    setDictionary(std::move(expanded));
    deferredArrayFields = false;
}
const PropertyStorage &Object::properties() {
    if (deferredArrayFields)
        materializeArrayFields();
    if (!dictionary() && flavor == Flavor::Regex)
        materializeRegExpIndex();
    if (!dictionary() && (flavor == Flavor::Function || flavor == Flavor::Native))
        materializeFunctionProperties();
    if (auto *storage = dictionary()) {
        materializeArrayMethods();
        return *storage;
    }
    static const PropertyStorage empty(std::pmr::new_delete_resource());
    return empty;
}
PropertyStorage &Object::ensureProperties() {
    if (deferredArrayFields)
        materializeArrayFields();
    if (!dictionary() && flavor == Flavor::Regex)
        materializeRegExpIndex();
    if (!dictionary() && (flavor == Flavor::Function || flavor == Flavor::Native))
        materializeFunctionProperties();
    if (!dictionary())
        setDictionary(std::make_unique<PropertyStorage>());
    materializeArrayMethods();
    return *dictionary();
}
bool Object::hasNamedProperty(const std::string &key) const {
    if (const auto *storage = dictionary())
        return storage->fields.contains(key);
    if (flavor == Flavor::Function) {
        const auto &state = static_cast<const FunctionObject *>(this)->data;
        return state.propertiesPending &&
               (key == "name" || key == "length" || (state.constructible && key == "prototype"));
    }
    if (flavor == Flavor::Native)
        return static_cast<const NativeObject *>(this)->data.pendingArity >= 0 && (key == "name" || key == "length");
    return !readInlineOwnField(*this, key).is(Tag::Empty);
}
Property *Object::findProperty(const std::string &key) {
    if (deferredArrayFields && !readInlineOwnField(*this, key).is(Tag::Empty))
        materializeArrayFields();
    if (!dictionary() && flavor == Flavor::Regex && key == "lastIndex")
        materializeRegExpIndex();
    if (!dictionary() && (flavor == Flavor::Function || flavor == Flavor::Native)) {
        // Inherited method and symbol lookups need no own descriptors.
        if (!hasNamedProperty(key))
            return nullptr;
        materializeFunctionProperties();
    }
    auto *storage = dictionary();
    if (!storage)
        return nullptr;
    materializeArrayMethods();
    auto it = storage->fields.find(key);
    if (it == storage->fields.end())
        return nullptr;
    if (it->second.family != IntrinsicFamily::Ready) [[unlikely]] {
        auto &initializers = *storage->initializers;
        if (it->second.family == IntrinsicFamily::ScriptClosure)
            initializers.materializeScriptFunction(*initializers.realm, it->second);
        else
            initializers.load(it->second.family);
    }
    if (it->second.nativeMethod) [[unlikely]]
        storage->resolveMethod(it->first, it->second);
    return &it->second;
}
void Object::trace(Marker &m) {
    if (prototype && !prototype->marked)
        m.mark(prototype);
    if (elements.borrowed()) {
        m.mark(elements.literalOwner());
    } else {
        const auto values = elements.view();
        if (values.size() == 2) {
            auto field = [&](Value value) {
                if (value.is(Tag::Object))
                    m.mark(value.cell());
                else
                    m.mark(value);
            };
            field(values[0]);
            field(values[1]);
        } else if (values.size() <= Shape::maxFields) {
            // Small records often mix labels and scalars. Keep the common
            // flat-string mark in this traversal, without enqueueing a cell.
            for (auto field : values) {
                if (field.is(Tag::String))
                    m.mark(field.stringCell());
                else
                    m.mark(field);
            }
        } else {
            m.markValues(values);
        }
    }
    const auto *storage = dictionary();
    if (!storage)
        return;
    m.mark(storage->methodPrototype);
    if (storage->initializers)
        m.mark(storage->initializers->origin);
    for (auto &[k, p] : storage->fields) {
        m.markKey(k);
        p.trace(m);
    }
    if (storage->privateFields)
        for (const auto &[key, property] : *storage->privateFields) {
            m.markKey(key);
            property.trace(m);
        }
    if (storage->sparse)
        for (auto &[key, value] : *storage->sparse)
            m.mark(value);
}
void Object::define(const std::string &k, Value v, bool enumerable, bool writable, bool configurable) {
    if (!shape() || !tryDefineShaped(k, v, enumerable, writable, configurable))
        defineDictionaryProperty(k, v, enumerable, writable, configurable);
}
bool Object::tryDefineShaped(const std::string &key, Value value, bool enumerable, bool writable, bool configurable) {
    auto *layout = shape();
    const int position = layout->find(key);
    if (position >= 0) {
        const auto offset = unsigned(position);
        if (layout->enumerable(offset) != enumerable || layout->writable(offset) != writable ||
            layout->configurable(offset) != configurable)
            return false;
        elements.edit(layout->budget->allocations)[offset] = value;
        return true;
    }
    auto *next = layout->extend(key, enumerable, writable, configurable);
    if (!next)
        return false;
    elements.push_back(layout->budget->allocations, value);
    setShape(next);
    indexedFields |= next->indexed;
    return true;
}
Property &Object::defineDictionaryProperty(const std::string &k, Value v, bool enumerable, bool writable,
                                          bool configurable) {
    materializeProperties();
    auto &storage = ensureProperties();
    auto [property, added] = storage.insert(k);
    if (added) {
        uint32_t index;
        if (!indexedFields && indexOf(k, index))
            indexedFields = true;
    }
    property = Property(v, enumerable, writable, configurable);
    return property;
}
bool indexOf(std::string_view s, uint32_t &index) {
    if (s.empty() || (s.size() > 1 && s[0] == '0'))
        return false;
    auto [p, e] = std::from_chars(s.data(), s.data() + s.size(), index);
    return e == std::errc{} && p == s.data() + s.size() && index != UINT32_MAX;
}
bool Object::fixedStringProperty(const std::string &key) const {
    uint32_t i;
    return stringBox() && (key == "length" || (indexOf(key, i) && i < primitiveValue().stringCell()->length));
}
bool Object::hasStringProperties() const {
    assert(primitiveWrapper);
    return static_cast<const BoxedPrimitive *>(this)->stringProperties;
}
Value Object::primitiveValue() const {
    return primitiveWrapper ? static_cast<const BoxedPrimitive *>(this)->value : Value::empty();
}
bool truth(Value v) {
    switch (v.tag()) {
    case Tag::Number:
        return v.asNumber() != 0 && !std::isnan(v.asNumber());
    case Tag::Boolean:
        return v.asBoolean();
    case Tag::BigInt:
        return !v.big().zero();
    case Tag::Symbol:
        return true;
    case Tag::String:
        return v.stringCell()->length != 0;
    case Tag::Object:
        return !v.object()->isHTMLDDA;
    default:
        return false;
    }
}
bool sameValue(Value a, Value b) {
    if (a.is(Tag::Number) && b.is(Tag::Number)) {
        if (std::isnan(a.asNumber()) && std::isnan(b.asNumber()))
            return true;
        if (a.asNumber() == 0 && b.asNumber() == 0)
            return std::signbit(a.asNumber()) == std::signbit(b.asNumber());
    }
    return equal(a, b);
}
bool equal(Value a, Value b) {
    if (a.tag() != b.tag())
        return false;
    switch (a.tag()) {
    case Tag::Number:
        return a.asNumber() == b.asNumber();
    case Tag::Boolean:
        return a.asBoolean() == b.asBoolean();
    case Tag::String: {
        auto *left = a.stringCell(), *right = b.stringCell();
        if (left == right)
            return true;
        if (left->length != right->length)
            return false;
        if (auto units = left->flatWide())
            return right->equals(*units);
        if (auto bytes = left->flatLatin())
            return right->equals(*bytes);
        return left->compare(*right) == std::strong_ordering::equal;
    }
    case Tag::BigInt:
        return a.big().compare(b.big()) == 0;
    case Tag::Symbol:
    case Tag::Object:
        return a.cell() == b.cell();
    default:
        return true;
    }
}
} // namespace rockjs
