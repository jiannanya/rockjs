#pragma once
#include "platform/small_vector.hpp"
#include "runtime/allocation_trace.hpp"
#include "runtime/bigint.hpp"
#include "runtime/cell_arena.hpp"
#include "runtime/elements.hpp"
#include "runtime/flat_string_storage.hpp"
#include "runtime/uint32.hpp"
#include "rockjs/memory_usage.hpp"
#include "runtime/regexp.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <compare>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <variant>
namespace rockjs {
struct Collection;
struct FinalizationRegistry;
struct TypedView;
struct Cell;
class Heap;
struct Object;
struct FunctionObject;
struct DateObject;
struct RegExpObject;
struct MatchArray;
struct DetailedMatchArray;
enum class Flavor : uint8_t {
    ModuleNamespace,
    Plain,
    Array,
    Function,
    Native,
    Bound,
    Arguments,
    Error,
    Iterator,
    IteratorHelper,
    RegExpIterator,
    IteratorWrapper,
    Buffer,
    Typed,
    DataView,
    Collection,
    Date,
    Regex,
    File,
    Promise,
    Continuation,
    WeakRef,
    FinalizationRegistry,
    BindingReference,
    Proxy,
    RawJson,
    DisposableStack,
    HostWorker,
    ShadowRealm,
    ZipHelper,
    HostObject
};
template <Flavor F, typename Payload> struct ObjectWith;
using ViewObject = ObjectWith<Flavor::Typed, TypedView>;
struct Env;
template <size_t Capacity> struct EnvWithSlots;
using EnvWithTwoSlots = EnvWithSlots<2>;
using EnvWithFourSlots = EnvWithSlots<4>;
struct String;
class Marker {
    SmallVector<Cell *, 64> work;
    SmallVector<String *, 32> stringWork;
    std::vector<std::span<const Value>> valueRanges;
    static constexpr size_t rangeBatch = 256;
    std::vector<Collection *> weakCollections;
    std::vector<Value *> weakReferences;
    std::vector<FinalizationRegistry *> weakRegistries;

  public:
    explicit Marker(const std::unordered_map<std::string, Value> &symbols) : symbols(symbols) {}
    void markKey(const std::string &key) {
        if (!key.empty() && uint8_t(key[0]) == 255)
            mark(symbols.at(key));
    }

  private:
    const std::unordered_map<std::string, Value> &symbols;
    class EphemeronIndex;
    EphemeronIndex *ephemerons = nullptr;
    void markEphemeronValues(Cell *);
    bool finishEphemerons();
    bool markReference(Value value);

  public:
    bool mark(Cell *cell);
    bool mark(String *string);
    bool mark(Value value) { return value.needsTracing() && markReference(value); }
    // Large arrays expose their edges in batches while their storage stays fixed during marking.
    void markValues(std::span<const Value> values) {
        if (values.size() > rangeBatch)
            valueRanges.push_back(values);
        else
            for (auto value : values)
                mark(value);
    }
    void drain();
    void markWeak(Collection *collection) {
        weakCollections.push_back(collection);
    }
    void weakReference(Value &target) {
        weakReferences.push_back(&target);
    }
    void weakRegistry(FinalizationRegistry *registry) { weakRegistries.push_back(registry); }
    std::span<FinalizationRegistry *const> registries() const { return weakRegistries; }
    void finishWeak();
};
struct Cell {
    bool marked = false;
    virtual void trace(Marker &) {}
    virtual const Object *objectForMemoryReport() const { return nullptr; }
    virtual size_t literalBytes() const { return 0; }
    virtual ~Cell() = default;
};
struct RealmCell : Cell {
    struct FunctionMetadata {
        std::string_view name;
        int arity;
    };
    Heap &heap;
    Object *objectPrototype = nullptr;
    explicit RealmCell(Heap &owner) : heap(owner) {}
    virtual FunctionMetadata functionMetadata(int code) const = 0;
};
struct LiteralValues final : Cell {
    const std::vector<Value> values;
    explicit LiteralValues(std::vector<Value> values) : values(std::move(values)) {}
    void trace(Marker &marker) override { marker.markValues(values); }
    size_t literalBytes() const override { return values.capacity() * sizeof(Value); }
};
struct String final {
  private:
    enum class Form : uint32_t { Wide, Latin, BorrowedAscii, Rope, Slice, Repeat };
    // Form and the cached hash share one word in the string arena.
    Form form : 3;
    uint32_t latin1Known : 1 = false;
    mutable uint32_t asciiKnown : 1 = false;
    uint32_t cachedHash : 27 = 0;
    static constexpr uint32_t hashMask = (uint32_t(1) << 27) - 1;

  public:
    bool isMarked() const;
    bool hasChildren() const { return form == Form::Rope || form == Form::Slice || form == Form::Repeat; }
    static constexpr size_t maxLength = 0x1fffffff;
    const uint32_t length;
    String(String *base, size_t start, size_t size);
    size_t backingLength() const;
    String *repeatUnit() const {
        return form == Form::Repeat ? repeated : nullptr;
    }
    std::u16string_view view();
    std::u16string_view view(std::u16string &scratch);
    explicit String(std::u16string);
    explicit String(std::string narrow)
        : form(Form::Latin), latin1Known(true), length(narrow.size()), latin(std::move(narrow)) {}
    explicit String(std::string_view narrow)
        : form(Form::Latin), latin1Known(true), length(narrow.size()), latin(narrow) {}
    struct ProgramAscii { std::string_view bytes; };
    explicit String(ProgramAscii input)
        : form(Form::BorrowedAscii), latin1Known(true), length(input.bytes.size()), borrowedAscii(input.bytes) {}
    explicit String(std::u16string_view source);
    ~String();
    String(const String &) = delete;
    String &operator=(const String &) = delete;
    std::optional<std::string_view> asciiView() const;
    std::optional<std::string_view> latin1View() const;
    std::optional<std::string_view> latin1View(std::string &scratch);
    std::string_view retainLatin1(std::string &scratch);
    size_t ownedBackingBytes() const {
        if (form == Form::Latin)
            return latin.backingBytes(length);
        if (form == Form::Wide)
            return wide.backingBytes(length);
        return 0;
    }
    std::optional<std::string_view> flatLatin() const {
        if (form == Form::Latin)
            return latin.view(length);
        if (form == Form::BorrowedAscii)
            return borrowedAscii;
        return {};
    }
    std::optional<std::u16string_view> flatWide() const {
        return form == Form::Wide ? std::optional(wide.view(length)) : std::nullopt;
    }
    void ensureBacking();
    std::strong_ordering compare(String &other);
    bool equals(std::u16string_view);
    bool equals(std::string_view);
    uint32_t hashCodeUnits();
    char16_t codeUnitAt(size_t offset);
    void copyRange(size_t offset, size_t count, char16_t *out);
    String(String *a, String *b)
        : form(Form::Rope), latin1Known(a->fitsLatin1() && b->fitsLatin1()),
          length(a->length + b->length), rope{a, b} {}
    String(String *base, size_t copies);
    std::u16string_view flatten();
    void trace(Marker &) const;

  private:
    struct Rope {
        String *left, *right;
    };
    struct Slice {
        String *base;
        size_t offset;
    };
    // The discriminator fits alongside the cell mark and length. Only the
    // two owning string representations require destruction when flattened.
    union {
        FlatStringStorage<char16_t> wide;
        FlatStringStorage<char> latin;
        std::string_view borrowedAscii;
        Rope rope;
        Slice slice;
        String *repeated;
    };
    bool fitsLatin1() const;
    template <class Unit> void copyText(std::basic_string<Unit> &out);
    template <class Unit> void appendText(std::basic_string<Unit> &out);
};
using StringArena = CellArena<String, true>;
inline bool String::isMarked() const { return StringArena::isMarked(this); }
struct alignas(8) WordInteger {
    int64_t value;
    explicit WordInteger(int64_t n) : value(n) {}
};
using WordIntegerArena = CellArena<WordInteger, true>;
// Common multi-limb values keep their digits and mark together in one arena slot.
template<size_t LimbCount> struct alignas(8) PackedInteger {
    static constexpr size_t capacity = LimbCount;
    std::array<uint32_t, LimbCount> limbs;
    uint8_t size;
    bool negative;
    bool marked = false;
    PackedInteger(std::span<const uint32_t> digits, bool sign)
        : size(uint8_t(digits.size())), negative(sign) {
        assert(digits.size() <= capacity);
        std::copy(digits.begin(), digits.end(), limbs.begin());
    }
    BigIntView view() const { return {{limbs.data(), size}, negative}; }
};
struct alignas(8) Integer {
    [[no_unique_address]] BigInt value;
    bool marked = false;
    explicit Integer(BigInt &&n) : value(std::move(n)) {}
};
struct Symbol final : Cell {
    size_t id;
    bool defined : 1 = true;
    bool registered : 1 = false;
    bool privateName : 1 = false;
    bool pendingPrivateBrand : 1 = false;

  private:
    bool staticDescription : 1 = false;
    union {
        struct {
            size_t size;
            FlatStringStorage<char16_t> text;
        } owned;
        std::u16string_view builtin;
    };

  public:
    struct StaticDescription { std::u16string_view text; };
    Symbol(std::u16string text, size_t index)
        : id(index), owned{text.size(), FlatStringStorage<char16_t>(std::move(text))} {}
    Symbol(StaticDescription text, size_t index) : id(index), staticDescription(true), builtin(text.text) {}
    ~Symbol() override {
        if (!staticDescription)
            owned.text.release(owned.size);
    }
    std::u16string_view description() const { return staticDescription ? builtin : owned.text.view(owned.size); }
    std::u16string descriptiveString() const;
};
static_assert(alignof(WordInteger) >= 8 && alignof(Integer) >= 8 &&
              alignof(FourLimbInteger) >= 8 && alignof(NineLimbInteger) >= 8);
inline BigIntView Value::big() const {
    if (isInlineBigInt())
        return BigIntView(asInlineBigInt());
    switch (integerStorage()) {
    case IntegerStorage::Word:
        return BigIntView(wordInteger()->value);
    case IntegerStorage::FourLimbs:
        return fourLimbInteger()->view();
    case IntegerStorage::NineLimbs:
        return nineLimbInteger()->view();
    case IntegerStorage::General:
        break;
    }
    return BigIntView(integer()->value);
}
class Heap {
    std::unique_ptr<AllocationTrace> allocationTrace;
    AllocationBudget budget;
    std::vector<std::unique_ptr<Cell>> cells;
    // Non-arena cells have variable size (notably environments with inline
    // slots). Keep charges off the cells themselves and only for embedders.
    std::vector<size_t> cellCharges;
    void retainCell(std::unique_ptr<Cell>, size_t bytes);
    CellPagePool firstPages;
    CellArena<Object> objects{&firstPages};
    StringArena strings{&firstPages};
    String *accountFlatString(String *);
    WordIntegerArena integerWords{&firstPages};
    CellArena<FourLimbInteger> integerFourLimbs{&firstPages};
    CellArena<NineLimbInteger> integerNineLimbs{&firstPages};
    CellArena<Integer> integers{&firstPages};
    CellArena<RegExpObject> regexps{&firstPages};
    CellArena<MatchArray> regexpMatches{&firstPages};
    CellArena<DetailedMatchArray> detailedRegExpMatches{&firstPages};
    CellArena<FunctionObject> functions{&firstPages};
    CellArena<DateObject> dates{&firstPages};
    CellArena<ViewObject> views{&firstPages};
    CellArena<Symbol> symbols{&firstPages};
    CellArena<EnvWithTwoSlots> pairedEnvironments{&firstPages};
    CellArena<EnvWithFourSlots> fourSlotEnvironments{&firstPages};
    Value packInteger(std::span<const uint32_t>, bool negative);
    void traceCellRelease(const Cell &) const noexcept;

  public:
    Heap();
    ~Heap();
    void traceAllocations(Output);
    template <typename T, typename... Args> T *make(Args &&...args) {
        auto p = std::make_unique<T>(std::forward<Args>(args)...);
        auto *raw = p.get();
        if constexpr (requires { raw->data.trackAllocations(budget); })
            raw->data.trackAllocations(budget);
        if (budget.account()) [[unlikely]]
            retainCell(std::move(p), sizeof(T) + raw->literalBytes());
        else
            cells.push_back(std::move(p));
        budget.chargeCell(sizeof(T));
        if (allocationTrace) [[unlikely]]
            allocationTrace->allocated(raw, sizeof(T));
        return raw;
    }
    bool due() const {
        return budget.due();
    }
    void requestCollection() { budget.requestCollection(); }
    bool collectionRequested() const { return budget.collectionRequested(); }
    HeapUsage memoryUsage() const;
    AllocationBudget &allocationBudget() noexcept { return budget; }
    const AllocationBudget &allocationBudget() const noexcept { return budget; }
    void chargeStorage(size_t bytes) { budget.chargeStorage(bytes); }
    Env *makeEnvironment(Env *parent, int layout, size_t slots);
    String *makeString(std::u16string);
    String *makeString(std::u16string_view);
    String *makeString(std::string);
    String *makeString(std::string_view);
    String *makeString(String::ProgramAscii);
    String *makeString(String *left, String *right);
    String *makeString(String *base, size_t start, size_t count);
    String *makeRepeatedString(String *, size_t copies);
    WordInteger *makeIntegerWord(int64_t);
    Value makeInteger(BigInt &&);
    Value copyInteger(const BigInt &);
    Object *makeObject(Flavor, Object *, RealmCell *realm = nullptr);
    MatchArray *makeMatchArray(Object *, Value input = Value::empty(), size_t index = 0);
    DetailedMatchArray *makeDetailedMatchArray(Object *, Value input = Value::empty(), size_t index = 0);
    DateObject *makeDateObject(Object *, double milliseconds);
    ViewObject *makeTypedView(Object *prototype, TypedView);
    Symbol *makeSymbol(std::u16string description, size_t index);
    Symbol *makeWellKnownSymbol(std::u16string_view description, size_t index);
    void sweep();
};
struct Env : Cell {
    bool varScope = false, globalScope = false, retainedByClosure = false;
    int layout;
    Env *parent;
    using Bindings = std::unordered_map<std::string, Value>;
    std::unique_ptr<Bindings> dynamic;
    Value *findDynamic(const std::string &key) {
        if (!dynamic)
            return nullptr;
        auto it = dynamic->find(key);
        return it == dynamic->end() ? nullptr : &it->second;
    }
    Value &dynamicBinding(const std::string &key) {
        if (!dynamic)
            dynamic = std::make_unique<Bindings>();
        return (*dynamic)[key];
    }
    std::span<Value> slots;
    Env(Env *parent = nullptr, int layout = -1, std::span<Value> slots = {}) noexcept
        : layout(layout), parent(parent), slots(slots) {}
    // Layout-backed environments and their slots share an allocation.
    static void operator delete(void *memory) noexcept { ::operator delete(memory); }
    void setSlots(std::initializer_list<Value> values) {
        assert(values.size() == slots.size());
        std::copy(values.begin(), values.end(), slots.begin());
    }
    void trace(Marker &) override;
};
struct ObjectEnv final : Env {
    Object *object;
    ObjectEnv(Env *parent, int layout, Object *object) : Env(parent, layout), object(object) {}
    void trace(Marker &) override;
};
template <size_t Capacity> struct EnvWithSlots final : Env {
    std::array<Value, Capacity> values;
    EnvWithSlots(Env *parent, int layout, size_t count = Capacity) : Env(parent, layout) {
        values.fill(Value::empty());
        slots = std::span<Value>(values).first(count);
    }
};
enum class IntrinsicFamily : uint8_t {
    Ready,
    Binary,
    Collections,
    Math,
    Reflect,
    Promise,
    RegExp,
    Date,
    Error,
    TypeError,
    ReferenceError,
    RangeError,
    EvalError,
    URIError,
    SyntaxError,
    AggregateError,
    SuppressedError,
    InternalError,
    Strings,
    Numbers,
    Booleans,
    Iterators,
    SymbolAndBigInt,
    Atomics,
    Finalization,
    DataViews,
    SharedBuffers,
    DisposableStacks,
    TypedI8,
    TypedU8,
    TypedClamped,
    TypedI16,
    TypedU16,
    TypedI32,
    TypedU32,
    TypedF32,
    TypedF64,
    TypedF16,
    TypedBigI64,
    TypedBigU64,
    Console,
    Performance,
    Json,
    WeakReferences,
    ArrayUnscopables,
    DatePrototype,
    Objects,
    Proxies,
    Arrays,
    ScriptArguments,
    ScriptClosure,
    FunctionConstructor,
    RestrictedAccessors,
    ShadowRealm
};
static_assert(unsigned(IntrinsicFamily::ShadowRealm) < 64);
struct Property;
struct GlobalInitializers {
    class Machine *realm;
    void (*install)(Machine &, IntrinsicFamily);
    uint64_t pending = 0;
    Cell *origin = nullptr;
    void (*materializeScriptFunction)(Machine &, Property &) = nullptr;
    void load(IntrinsicFamily family) {
        uint64_t bit = UINT64_C(1) << unsigned(family);
        if (pending & bit) {
            pending &= ~bit;
            try {
                install(*realm, family);
            } catch (...) {
                pending |= bit;
                throw;
            }
        }
    }
};
struct Property {
  private:
    Value primary;
    Value setterSlot;
    bool accessor = false;

  public:
    bool writable = true, enumerable = true, configurable = true;
    IntrinsicFamily family = IntrinsicFamily::Ready;
    uint8_t nativeArity = 0;
    uint16_t nativeMethod = 0;

    Property() = default;
    explicit Property(Value value, bool enumerable = true, bool writable = true, bool configurable = true)
        : primary(value), writable(writable), enumerable(enumerable), configurable(configurable) {}
    bool isAccessor() const { return accessor; }
    void setAccessor(bool enabled = true) {
        if (accessor == enabled)
            return;
        primary = {};
        setterSlot = {};
        writable = false;
        accessor = enabled;
    }
    Value value() const { return accessor ? Value{} : primary; }
    Value &data() {
        assert(!accessor);
        return primary;
    }
    const Value &data() const {
        assert(!accessor);
        return primary;
    }
    Value &getter() {
        assert(accessor);
        return primary;
    }
    Value getter() const {
        assert(accessor);
        return primary;
    }
    Value &setter() {
        assert(accessor);
        return setterSlot;
    }
    Value setter() const {
        assert(accessor);
        return setterSlot;
    }
    void trace(Marker &marker) const {
        marker.mark(primary);
        if (accessor)
            marker.mark(setterSlot);
    }
};
struct BoundCall {
    Value target, receiver;
    std::vector<Value> arguments;
};
struct ShapeBudget {
    AllocationBudget &allocations;
    size_t remaining = 4096;
};
// Shapes describe insertion-ordered ordinary string properties shared by many objects.
struct Shape {
    static constexpr unsigned maxFields = 32;
    static constexpr size_t maxKeyBytes = 128;
    Shape *parent = nullptr;
    std::string key;
    uint64_t fingerprint = 0;
    unsigned size = 0;
    uint32_t nonEnumerable = 0, nonWritable = 0, nonConfigurable = 0;
    ShapeBudget *budget = nullptr;
    bool indexed = false;
    bool simpleJsonKey = false;
    std::vector<std::pair<unsigned, Shape *>> removed;
    Shape *withoutMask(uint32_t fields);
    std::vector<std::unique_ptr<Shape>> children;
    int find(std::string_view) const;
    int findFlatString(const String &) const;
    bool enumerable(unsigned offset) const { return !(nonEnumerable & (UINT32_C(1) << offset)); }
    bool writable(unsigned offset) const { return !(nonWritable & (UINT32_C(1) << offset)); }
    bool configurable(unsigned offset) const { return !(nonConfigurable & (UINT32_C(1) << offset)); }
    Shape *extend(const std::string &, bool enumerable = true, bool writable = true, bool configurable = true);
    std::vector<std::string> names(bool enumerableOnly = false) const;
};
inline bool isPrivateKey(const std::string &key) {
    return key.size() >= 2 && key[0] == char(255) && key[1] == '#';
}
struct PropertyStorage {
    uint64_t revision = 0;
    Shape *layout = nullptr;
    GlobalInitializers *initializers = nullptr;
    Object *methodPrototype = nullptr;
    void resolveMethod(const std::string &, Property &);
    std::unique_ptr<std::unordered_map<std::string, Property>> privateFields;
    using Fields = std::pmr::unordered_map<std::string, Property>;
    Fields fields{transientMemory()};
    PropertyStorage() = default;
    explicit PropertyStorage(std::pmr::memory_resource *resource) : fields(resource) {}
    // Unordered map nodes keep their addresses across rehash. Reuse each
    // node for insertion order and descriptor lookup.
    std::pmr::vector<const Fields::value_type *> order{fields.get_allocator()};
    void reserve(size_t count) {
        fields.reserve(count);
        order.reserve(count);
    }
    std::pair<Property &, bool> insert(const std::string &);
    void erase(Fields::const_iterator);
    void eraseIndicesFrom(uint32_t);
    using SparseElements = std::pmr::unordered_map<uint32_t, Value>;
    std::unique_ptr<SparseElements> sparse;
    const SparseElements &sparseElements() const {
        static const SparseElements empty;
        return sparse ? *sparse : empty;
    }
    SparseElements &ensureSparseElements() {
        if (!sparse)
            sparse = std::make_unique<SparseElements>(fields.get_allocator());
        return *sparse;
    }
};
struct Object : Cell {
    int8_t collectionBrand = -1;
    bool deferredArrayFields : 1 = false;
    bool indexedFields : 1 = false;
    bool extensible : 1 = true;
    bool isHTMLDDA : 1 = false;
    bool primitiveWrapper : 1 = false;
    bool deferredArrayMethods : 1 = false;
    bool proxyCallable : 1 = false;
    bool immutablePrototype : 1 = false;
    Flavor flavor;
    uint32_t length = 0;
    int functionIndex() const;
    void setFunctionIndex(int index);
  private:
    // Ordinary objects reference a shape directly. A dictionary can retain a
    // shape while it holds private fields for that object.
    static constexpr uintptr_t dictionaryTag = 1;
    static_assert(alignof(Shape) > dictionaryTag && alignof(PropertyStorage) > dictionaryTag);
    uintptr_t namedProperties = 0;
    void setDictionary(std::unique_ptr<PropertyStorage>);

  public:
    PropertyStorage *dictionary() const {
        return namedProperties & dictionaryTag
                   ? reinterpret_cast<PropertyStorage *>(namedProperties & ~dictionaryTag)
                   : nullptr;
    }
    Shape *shape() const {
        if (auto *storage = dictionary())
            return storage->layout;
        return namedProperties ? reinterpret_cast<Shape *>(namedProperties) : nullptr;
    }
    void setShape(Shape *shape) {
        if (auto *storage = dictionary())
            storage->layout = shape;
        else
            namedProperties = shape ? reinterpret_cast<uintptr_t>(shape) : 0;
    }
    void materializeFunctionProperties();
    void materializeRegExpIndex();
    void materializeArrayFields();
    void materializeArrayMethods() {
        if (deferredArrayMethods) [[unlikely]]
            dictionary()->initializers->load(IntrinsicFamily::Arrays);
    }
    const PropertyStorage &properties();
    PropertyStorage &ensureProperties();
    Property *findProperty(const std::string &key);
    bool hasNamedProperty(const std::string &key) const;
    void eraseSparse(uint32_t key) {
        if (auto *storage = dictionary(); storage && storage->sparse)
            storage->sparse->erase(key);
    }
    const Value *readShapedField(std::string_view) const;
    bool eraseShapedFields(uint32_t fields);
    Value *shapedField(const std::string &, bool writing = false);
    bool tryDefineShaped(const std::string &, Value, bool enumerable, bool writable, bool configurable);
    void materializeProperties();
    uint64_t propertyRevision() const {
        auto *storage = dictionary();
        return storage ? storage->revision : 0;
    }
    Object *prototype;
    DenseElements elements;
    Object(Flavor f, Object *p) : flavor(f), prototype(p) {}
    Object(const Object &) = delete;
    Object &operator=(const Object &) = delete;
    ~Object() override { delete dictionary(); }
    bool callable() const {
        return flavor == Flavor::Native || flavor == Flavor::Function || flavor == Flavor::Bound ||
               proxyCallable;
    }
    bool stringBox() const {
        return primitiveWrapper && hasStringProperties();
    }
    bool hasStringProperties() const;
    Value primitiveValue() const;
    bool fixedStringProperty(const std::string &) const;
    bool indexed() const {
        return flavor == Flavor::Array || flavor == Flavor::Arguments || flavor == Flavor::Typed;
    }
    void define(const std::string &key, Value value, bool enumerable = true, bool writable = true,
                bool configurable = true);
    Property &defineDictionaryProperty(const std::string &key, Value value, bool enumerable = true,
                                       bool writable = true, bool configurable = true);
    void trace(Marker &) override;
    const Object *objectForMemoryReport() const override { return this; }
};
inline Object *Value::object() const {
    return static_cast<Object *>(cell());
}
inline std::u16string_view Value::string() const {
    return stringCell()->flatten();
}
inline Value obj(Object *o) {
    return Value::reference(Tag::Object, o);
}
inline bool equalsNullish(Value v) {
    return v.nullish() || (v.is(Tag::Object) && v.object()->isHTMLDDA);
}
using NumberTextBuffer = std::array<char, 32>;
std::string_view numberText(double, NumberTextBuffer &);
std::string numberText(double);
std::string numberRadixText(double, unsigned radix, bool quickJSCompatibility);
bool jsWhitespace(char16_t);
bool truth(Value);
bool equal(Value, Value);
bool sameValue(Value, Value);
bool indexOf(std::string_view, uint32_t &);
} // namespace rockjs
