#pragma once
#include "runtime/buffer_storage.hpp"
#include "runtime/collection.hpp"
#include "runtime/typed_array.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <unordered_set>
#include <utility>

namespace rockjs {
// Each of these internal slots exists only on objects of its own brand.
struct DataViewState {
    Object *buffer = nullptr;
    uint32_t offset = 0, fixedLength = 0;
    bool tracksLength = false;
    bool outOfBounds() const;
    uint32_t length() const;
};
struct PropertyEnumeration {
    Object *current = nullptr;
    std::vector<std::string> names;
    std::unordered_set<std::string> visited;
    bool loaded = false, snapshot = false;
};
struct IteratorState {
    static constexpr int SynchronousRecord = 4, AsyncFromSyncRecord = 5, AsynchronousRecord = 6;
    static constexpr int IndexedKeys = 7, IndexedEntries = 8;
    enum class Brand : uint8_t { Array, String, Map, Set, Internal };
    int iteration = 0;
    Value next;
    uint64_t cursor = 0;
    bool values = false;
    std::unique_ptr<PropertyEnumeration> enumeration;
    Brand brand = Brand::Internal;
    Value target;
};
inline void tracePayload(Marker &m, BoundCall &call) {
    m.mark(call.target);
    m.mark(call.receiver);
    for (auto v : call.arguments)
        m.mark(v);
}
inline void tracePayload(Marker &m, IteratorState &it) {
    m.mark(it.target);
    m.mark(it.next);
    if (it.enumeration)
        m.mark(it.enumeration->current);
}
inline void tracePayload(Marker &m, DataViewState &view) {
    m.mark(view.buffer);
}
inline void tracePayload(Marker &m, TypedView &view) {
    m.mark(view.buffer);
}
struct BindingReference {
    enum class Kind { Local, Import, Eval, With, Global, Unresolved };
    Kind kind;
    Env *env;
    Object *base;
    int name, slot;
};
inline void tracePayload(Marker &m, BindingReference &ref) {
    m.mark(ref.env);
    m.mark(ref.base);
}
struct WeakTarget {
    Value value;
};
inline void tracePayload(Marker &m, WeakTarget &target) {
    if (!target.value.is(Tag::Undefined))
        m.weakReference(target.value);
}
inline void tracePayload(Marker &m, Collection &data) {
    if (data.weak)
        m.markWeak(&data);
    else
        for (auto [key, value] : data.entries) {
            m.mark(key);
            m.mark(value);
        }
}
template <Flavor F, typename Payload> struct ObjectWith final : Object {
    static constexpr Flavor brand = F;
    Payload data;
    template <typename... Args>
    explicit ObjectWith(Object *proto, Args &&...args)
        : Object(F, proto), data(std::forward<Args>(args)...) {}
    void trace(Marker &m) override {
        Object::trace(m);
        if constexpr (requires { tracePayload(m, data); })
            tracePayload(m, data);
    }
};
// Ordinary script functions always create a nonconfigurable prototype data property
// when constructible. Its value may change while its owning dictionary entry stays live.
enum class ClassMemberKind;
struct ClassElement {
    ClassMemberKind kind;
    bool isStatic;
    std::string key;
    Value function;
};
struct ClassState {
    Object *home = nullptr;
    std::vector<ClassElement> elements;
};
struct Code;
struct FunctionState {
    // A Program appends to a deque, so already published bodies keep
    // their addresses across eval and module loading.
    Code *body = nullptr;
    std::unique_ptr<ClassState> classState;
    Property *prototype = nullptr;
    RealmCell *realm = nullptr;
    Env *environment = nullptr;
    bool propertiesPending : 1 = false;
    bool constructible : 1 = false;
    bool nameScopePending : 1 = false;
    // Only direct, immutable target[key] trap bodies can be remembered.
    bool directProxyRead : 1 = false;
    bool directProxyWrite : 1 = false;
    int code = -1;
};
inline void tracePayload(Marker &m, FunctionState &state) {
    m.mark(state.realm);
    m.mark(state.environment);
    if (!state.classState)
        return;
    m.mark(state.classState->home);
    for (const auto &element : state.classState->elements) {
        m.markKey(element.key);
        m.mark(element.function);
    }
}
struct NativeMetadata {
    std::string initialName;
    // A nonnegative arity identifies metadata that has not been exposed yet.
    int pendingArity = -1;
    int code = -1;
    RealmCell *realm = nullptr;
    Cell *closure = nullptr;
};
inline void tracePayload(Marker &m, NativeMetadata &state) {
    m.mark(state.realm);
    m.mark(state.closure);
}
using NativeObject = ObjectWith<Flavor::Native, NativeMetadata>;
struct FunctionObject final : Object {
    static constexpr Flavor brand = Flavor::Function;
    FunctionState data;
    explicit FunctionObject(Object *prototype) : Object(brand, prototype) {}
    void trace(Marker &) override;
};
using BoundObject = ObjectWith<Flavor::Bound, BoundCall>;
struct DateObject final : Object {
    static constexpr Flavor brand = Flavor::Date;
    double data;
    DateObject(Object *prototype, double milliseconds) : Object(brand, prototype), data(milliseconds) {}
};
struct BoxedPrimitive final : Object {
    const Value value;
    const bool stringProperties;
    enum class Properties { Automatic, Ordinary };
    BoxedPrimitive(Object *prototype, Value input, Properties properties = Properties::Automatic)
        : Object(Flavor::Plain, prototype), value(input),
          stringProperties(input.is(Tag::String) && properties == Properties::Automatic) {
        primitiveWrapper = true;
    }
    void trace(Marker &marker) override {
        Object::trace(marker);
        marker.mark(value);
    }
};
struct IteratorObject : Object {
    static constexpr Flavor brand = Flavor::Iterator;
    IteratorState data;
    explicit IteratorObject(Object *prototype) : Object(brand, prototype) {}
    void trace(Marker &marker) override {
        Object::trace(marker);
        tracePayload(marker, data);
    }
};
struct CollectionIteratorObject final : IteratorObject {
    Collection::Cursor order;
    CollectionIteratorObject(Object *prototype, Collection &collection)
        : IteratorObject(prototype), order(collection) {}
};
struct RegExpIteratorState {
    Value matcher, input;
    bool global, unicode;
};
inline void tracePayload(Marker &m, RegExpIteratorState &state) {
    m.mark(state.matcher);
    m.mark(state.input);
}
using RegExpIteratorObject = ObjectWith<Flavor::RegExpIterator, RegExpIteratorState>;
struct DirectIterator {
    Value source, next;
};
inline void tracePayload(Marker &m, DirectIterator &it) {
    m.mark(it.source);
    m.mark(it.next);
}
enum class HelperKind { Map, Filter, FlatMap, Drop, Take, Concat };
struct HelperState {
    HelperKind kind;
    DirectIterator outer, inner;
    Value callback;
    double remaining = 0, index = 0;
    bool running = false, done = false;
    std::vector<std::pair<Value, Value>> inputs;
    size_t cursor = 0;
};
inline void tracePayload(Marker &m, HelperState &h) {
    tracePayload(m, h.outer);
    tracePayload(m, h.inner);
    m.mark(h.callback);
    for (auto &[source, method] : h.inputs) {
        m.mark(source);
        m.mark(method);
    }
}
using HelperObject = ObjectWith<Flavor::IteratorHelper, HelperState>;
using WrapperObject = ObjectWith<Flavor::IteratorWrapper, DirectIterator>;
struct ArgumentsState {
    std::vector<int> map;
    Env *environment = nullptr;
};
inline void tracePayload(Marker &m, ArgumentsState &state) { m.mark(state.environment); }
using ArgumentsObject = ObjectWith<Flavor::Arguments, ArgumentsState>;
struct ProxyState {
    Value target, handler;
    bool constructible;
};
inline void tracePayload(Marker &m, ProxyState &state) {
    m.mark(state.target);
    m.mark(state.handler);
}
using ProxyObject = ObjectWith<Flavor::Proxy, ProxyState>;
using BufferObject = ObjectWith<Flavor::Buffer, BufferStorage>;
using DataViewObject = ObjectWith<Flavor::DataView, DataViewState>;
using ReferenceObject = ObjectWith<Flavor::BindingReference, BindingReference>;
using WeakRefObject = ObjectWith<Flavor::WeakRef, WeakTarget>;
using CollectionObject = ObjectWith<Flavor::Collection, Collection>;
// Read immutable initial fields in place until reflection or mutation needs
// ordinary property descriptors. An empty value denotes an absent property.
struct DeferredArray : Object {
    explicit DeferredArray(Object *proto) : Object(Flavor::Array, proto) {
        deferredArrayFields = true;
    }
    virtual Value readMetadata(std::string_view key) const = 0;
    virtual void populateFields(PropertyStorage &) = 0;
};
struct MatchArray : DeferredArray {
    enum Field : size_t { Index, Input, Groups, Indices, FieldCount };
    static constexpr std::array<const char *, FieldCount> fieldNames{"index", "input", "groups", "indices"};
  private:
    const Value index, input;
    virtual Value extraField(Field field) const {
        return field == Groups ? Value{} : Value::empty();
    }

  public:
    MatchArray(Object *proto, Value input, size_t position)
        : DeferredArray(proto), index(input.is(Tag::Empty) ? input : Value::number(position)),
          input(input) {}
    Value field(Field name) const {
        if (name == Index)
            return index;
        if (name == Input)
            return input;
        return extraField(name);
    }
    Value readMetadata(std::string_view key) const final {
        for (size_t id = 0; id < fieldNames.size(); ++id)
            if (key == fieldNames[id])
                return field(Field(id));
        return Value::empty();
    }
    void populateFields(PropertyStorage &) final;
    void trace(Marker &marker) override {
        Object::trace(marker);
        if (deferredArrayFields)
            marker.mark(input);
    }
};
struct DetailedMatchArray final : MatchArray {
    Value groups, indices = Value::empty();
    using MatchArray::MatchArray;
    void trace(Marker &marker) override {
        MatchArray::trace(marker);
        if (deferredArrayFields) {
            marker.mark(groups);
            marker.mark(indices);
        }
    }

  private:
    Value extraField(Field field) const override { return field == Groups ? groups : indices; }
};
struct RegExpState {
    std::shared_ptr<const Regex> code;
    // The default lastIndex descriptor stores unsigned offsets inline.
    static_assert(String::maxLength <= INT32_MAX);
    uint32_t lastIndex : 31 = 0;
    uint32_t legacyEnabled : 1 = true;
    uint32_t legacyRealm = 0;
};
struct RegExpObject final : Object {
    static constexpr Flavor brand = Flavor::Regex;
    RegExpState data;
    explicit RegExpObject(Object *prototype) : Object(brand, prototype) {}
};
inline bool hasInlineRegExpIndex(const Object &object, std::string_view key) {
    return object.flavor == Flavor::Regex && key == "lastIndex" && !object.dictionary();
}
inline bool trySetInlineRegExpIndex(Object &object, std::string_view key, Value value) {
    if (!hasInlineRegExpIndex(object, key) || !value.is(Tag::Number))
        return false;
    const auto index = value.asNumber();
    if (std::signbit(index) || !(index <= INT32_MAX) || std::trunc(index) != index)
        return false;
    static_cast<RegExpObject &>(object).data.lastIndex = uint32_t(index);
    return true;
}
inline Value readInlineOwnField(const Object &object, std::string_view key) {
    if (object.deferredArrayFields)
        return static_cast<const DeferredArray &>(object).readMetadata(key);
    if (hasInlineRegExpIndex(object, key))
        return Value::number(static_cast<const RegExpObject &>(object).data.lastIndex);
    return Value::empty();
}
enum class FileStream { Borrowed, File, Pipe };
struct FileState {
    std::FILE *stream = nullptr;
    FileStream kind = FileStream::Borrowed;
    static int closeStream(std::FILE *, FileStream) noexcept;
    ~FileState() { closeStream(stream, kind); }
};
using FileObject = ObjectWith<Flavor::File, FileState>;

struct WorkerHandle {
    size_t endpoint;
    Cell *realm;
};
inline void tracePayload(Marker &marker, WorkerHandle &worker) { marker.mark(worker.realm); }
using HostWorkerObject = ObjectWith<Flavor::HostWorker, WorkerHandle>;

template <typename T> auto &payload(Object *o) {
    assert(o && o->flavor == T::brand);
    return static_cast<T *>(o)->data;
}
template <typename T> auto *payloadIf(Object *o) {
    return o && o->flavor == T::brand ? &payload<T>(o) : nullptr;
}
inline bool TypedView::immutable() const {
    return payload<BufferObject>(buffer).isImmutable();
}
inline Code &scriptBody(Object *function) {
    auto *body = payload<FunctionObject>(function).body;
    assert(body);
    return *body;
}
inline int Object::functionIndex() const {
    if (flavor == Flavor::Function)
        return static_cast<const FunctionObject *>(this)->data.code;
    if (flavor == Flavor::Native)
        return static_cast<const NativeObject *>(this)->data.code;
    return proxyCallable ? 0 : -1;
}
inline void Object::setFunctionIndex(int index) {
    if (flavor == Flavor::Function)
        payload<FunctionObject>(this).code = index;
    else
        payload<NativeObject>(this).code = index;
}
inline std::span<int> argumentMap(Object *o) {
    if (auto *state = payloadIf<ArgumentsObject>(o))
        return state->map;
    return {};
}
inline Value *mappedArgument(Object *o, size_t index) {
    auto *state = payloadIf<ArgumentsObject>(o);
    if (!state || index >= state->map.size() || state->map[index] < 0)
        return nullptr;
    return &state->environment->slots[state->map[index]];
}
} // namespace rockjs
