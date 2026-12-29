#include "runtime/object_payload.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>
namespace rockjs {
using N = Native;
namespace {
struct ErrorIntrinsic {
    const char *name;
    Native constructor;
    uint8_t arity = 1;
};
constexpr ErrorIntrinsic errorIntrinsics[] = {
    {"Error", N::Error}, {"TypeError", N::TypeError}, {"ReferenceError", N::ReferenceError},
    {"RangeError", N::RangeError}, {"EvalError", N::EvalError}, {"URIError", N::URIError},
    {"SyntaxError", N::SyntaxError}, {"AggregateError", N::AggregateError, 2},
    {"SuppressedError", N::SuppressedError, 3}, {"InternalError", N::InternalError},
};
constexpr IntrinsicFamily errorFamily(size_t index) {
    return IntrinsicFamily(unsigned(IntrinsicFamily::Error) + index);
}
static_assert(errorFamily(std::size(errorIntrinsics) - 1) == IntrinsicFamily::InternalError);

void resolveIntrinsic(Object *target, const std::string &name, IntrinsicFamily family, Value value) {
    auto &fields = target->dictionary()->fields;
    auto entry = fields.find(name);
    if (entry != fields.end() && entry->second.family == family) {
        entry->second.data() = value;
        entry->second.family = IntrinsicFamily::Ready;
    }
}
} // namespace
Object *Machine::nativeFunction(const char *name, N n, int arity) {
    auto *f = make(Flavor::Native, functionProto);
    payload<NativeObject>(f) = {name, arity, int(n), realmRecord};
    return f;
}
Object *Machine::intrinsicMethod(Object *host, const char *name, N n, int arity, const char *display) {
    auto *f = nativeFunction(display ? display : name, n, arity);
    host->define(name, obj(f), false);
    return f;
}
Property &Machine::deferMethod(Object *host, const char *name, N n, int arity, bool enumerable) {
    auto &field = host->defineDictionaryProperty(name, {}, enumerable);
    auto &storage = *host->dictionary();
    storage.methodPrototype = functionProto;
    field.nativeMethod = uint16_t(int(n) + 1);
    field.nativeArity = uint8_t(arity);
    return field;
}
void Machine::deferGetter(Object *host, const char *name, N native) {
    deferMethod(host, name, native).setAccessor(true);
}
void Machine::deferMethods(Object *host, std::span<const MethodDeclaration> methods) {
    for (auto [name, method, arity] : methods)
        deferMethod(host, name, method, arity);
}
Object *Machine::exportFunction(IntrinsicExports &exports, const char *name, N n, int arity) {
    auto *function = nativeFunction(name, n, arity);
    exports.emplace_back(name, obj(function));
    return function;
}
// Publish the two ordinary properties after the family's own methods.
// Their creation order is observable, even when the methods are lazy.
void Machine::linkConstructor(Object *function, Object *prototype) {
    function->define("prototype", obj(prototype), false, false, false);
    prototype->define("constructor", obj(function), false);
}
void Machine::getter(Object *host, const char *name, N n, const char *label) {
    std::string display = "get " + std::string(label ? label : name);
    auto *f = nativeFunction(display.c_str(), n, 0);
    auto &d = host->defineDictionaryProperty(name, {}, false);
    d.setAccessor();
    d.getter() = obj(f);
}

void Machine::deferGlobal(const char *name, IntrinsicFamily family, bool enumerable) {
    deferIntrinsic(global, name, family, enumerable, true);
}
void Machine::deferIntrinsic(Object *target, const std::string &name, IntrinsicFamily family, bool enumerable,
                             bool writable) {
    auto &field = target->defineDictionaryProperty(name, {}, enumerable, writable);
    auto &storage = *target->dictionary();
    storage.initializers = &globalInitializers;
    field.family = family;
    globalInitializers.pending |= UINT64_C(1) << unsigned(family);
}
void Machine::loadIntrinsics(IntrinsicFamily family) {
    if (family == IntrinsicFamily::RestrictedAccessors) {
        auto *thrower = make(Flavor::Native, functionProto);
        thrower->setFunctionIndex(int(N::ThrowRestricted));
        thrower->define("length", Value::number(0), false, false, false);
        thrower->define("name", text(""), false, false, false);
        thrower->extensible = false;
        throwTypeError = obj(thrower);
        auto &fields = functionProto->dictionary()->fields;
        for (const auto *name : {"caller", "arguments"}) {
            const auto entry = fields.find(name);
            if (entry == fields.end() || entry->second.family != family)
                continue;
            entry->second.getter() = entry->second.setter() = throwTypeError;
            entry->second.family = IntrinsicFamily::Ready;
        }
        return;
    }
    if (family == IntrinsicFamily::FunctionConstructor) {
        auto *function = nativeFunction("Function", N::FunctionCtor, 1);
        function->define("prototype", obj(functionProto), false, false, false);
        intrinsicFunctionConstructor = obj(function);
        resolveIntrinsic(global, "Function", family, intrinsicFunctionConstructor);
        resolveIntrinsic(functionProto, "constructor", family, intrinsicFunctionConstructor);
        return;
    }
    if (family == IntrinsicFamily::ScriptArguments) {
        std::vector<Value> values;
        values.reserve(initialArguments.size());
        for (const auto &argument : initialArguments)
            values.push_back(text(argument));
        resolveIntrinsic(global, "scriptArgs", family, array(values));
        initialArguments = {};
        return;
    }
    if (family == IntrinsicFamily::DatePrototype) {
        installDatePrototype();
        return;
    }
    if (family == IntrinsicFamily::ArrayUnscopables) {
        auto &fields = arrayProto->dictionary()->fields;
        auto property = fields.find(propertyKey(unscopablesSymbol));
        if (property == fields.end() || property->second.family != family)
            return;
        constexpr const char *names[] = {"at", "copyWithin", "entries", "fill", "find", "findIndex", "findLast",
                                        "findLastIndex", "flat", "flatMap", "includes", "keys", "toReversed",
                                        "toSorted", "toSpliced", "values"};
        auto *unscopables = make(Flavor::Plain, nullptr);
        unscopables->ensureProperties().reserve(std::size(names));
        for (auto name : names)
            unscopables->define(name, Value::boolean(true));
        property->second.data() = obj(unscopables);
        property->second.family = IntrinsicFamily::Ready;
        return;
    }
    IntrinsicExports exports;
    switch (family) {
    case IntrinsicFamily::Binary:
        installBinary(exports);
        break;
    case IntrinsicFamily::DataViews:
        installDataViews(exports);
        break;
    case IntrinsicFamily::SharedBuffers:
        installSharedBuffers(exports);
        break;
    case IntrinsicFamily::Atomics:
        installAtomics(exports);
        break;
    case IntrinsicFamily::Collections:
        installCollections(exports);
        break;
    case IntrinsicFamily::Math:
        installMath(exports);
        break;
    case IntrinsicFamily::Reflect:
        installReflect(exports);
        break;
    case IntrinsicFamily::Promise:
        installPromise(exports);
        break;
    case IntrinsicFamily::Iterators:
        installIterators(exports);
        break;
    case IntrinsicFamily::SymbolAndBigInt:
        installSymbolAndBigInt(exports);
        break;
    case IntrinsicFamily::Strings:
        installStrings(exports);
        break;
    case IntrinsicFamily::Numbers:
        installNumbers(exports);
        break;
    case IntrinsicFamily::Booleans:
        installBooleans(exports);
        break;
    case IntrinsicFamily::RegExp:
        installRegExp(exports);
        break;
    case IntrinsicFamily::Date:
        installDate(exports);
        break;
    case IntrinsicFamily::Error:
    case IntrinsicFamily::TypeError:
    case IntrinsicFamily::ReferenceError:
    case IntrinsicFamily::RangeError:
    case IntrinsicFamily::EvalError:
    case IntrinsicFamily::URIError:
    case IntrinsicFamily::SyntaxError:
    case IntrinsicFamily::AggregateError:
    case IntrinsicFamily::SuppressedError:
    case IntrinsicFamily::InternalError:
        installError(family, exports);
        break;
    case IntrinsicFamily::Finalization:
        installFinalization(exports);
        break;
    case IntrinsicFamily::DisposableStacks:
        installDisposableStacks(exports);
        break;
    case IntrinsicFamily::Console:
    case IntrinsicFamily::Performance:
    case IntrinsicFamily::Json:
        installNamespace(exports, family);
        break;
    case IntrinsicFamily::WeakReferences:
        weakRefProto = make(Flavor::Plain, objectProto);
        deferMethod(weakRefProto, "deref", N::WeakDeref);
        linkConstructor(exportFunction(exports, "WeakRef", N::WeakRefCtor, 1), weakRefProto);
        weakRefProto->define(propertyKey(tagSymbol), text("WeakRef"), false, false);
        break;
    case IntrinsicFamily::Objects:
        installObjectConstructor(exports);
        break;
    case IntrinsicFamily::Proxies: {
        auto *proxy = nativeFunction("Proxy", N::ProxyCtor, 2);
        deferMethod(proxy, "revocable", N::ProxyRevocable, 2);
        exports.emplace_back("Proxy", obj(proxy));
        break;
    }
    case IntrinsicFamily::Arrays: {
        arrayProto->deferredArrayMethods = false;
        try {
            installArrays(exports);
        } catch (...) {
            arrayProto->deferredArrayMethods = true;
            throw;
        }
        break;
    }
    case IntrinsicFamily::ShadowRealm:
        installShadowRealm(exports);
        break;
    default:
        if (family < IntrinsicFamily::TypedI8 || family > IntrinsicFamily::TypedBigU64)
            return;
        installTypedArray(exports, ElementType(unsigned(family) - unsigned(IntrinsicFamily::TypedI8)));
        break;
    }
    for (auto [key, value] : exports)
        resolveIntrinsic(global, key, family, value);
}
void Machine::installObjectConstructor(IntrinsicExports &exports) {
    auto *object = exportFunction(exports, "Object", N::Object, 1);
    static constexpr MethodDeclaration methods[] = {
        {"create", N::Create, 2},
        {"getPrototypeOf", N::GetPrototype, 1},
        {"setPrototypeOf", N::SetPrototype, 2},
        {"defineProperty", N::Descriptor, 3},
        {"defineProperties", N::DefineProperties, 2},
        {"getOwnPropertyNames", N::OwnNames, 1},
        {"getOwnPropertySymbols", N::OwnSymbols, 1},
        {"groupBy", N::GroupObject, 2},
        {"keys", N::Keys, 1},
        {"values", N::Values, 1},
        {"entries", N::Entries, 1},
        {"isExtensible", N::IsExtensible, 1},
        {"preventExtensions", N::PreventExtensions, 1},
        {"getOwnPropertyDescriptor", N::Describe, 2},
        {"getOwnPropertyDescriptors", N::Descriptors, 1},
        {"is", N::Is, 2},
        {"assign", N::Assign, 2},
        {"seal", N::Seal, 1},
        {"freeze", N::Freeze, 1},
        {"isSealed", N::IsSealed, 1},
        {"isFrozen", N::IsFrozen, 1},
        {"fromEntries", N::FromEntries, 1},
        {"hasOwn", N::HasOwnStatic, 2},
    };
    object->ensureProperties().reserve(std::size(methods) + 3);
    deferMethods(object, methods);
    object->define("prototype", obj(objectProto), false, false, false);
    resolveIntrinsic(objectProto, "constructor", IntrinsicFamily::Objects, obj(object));
}
void Machine::installNamespace(IntrinsicExports &exports, IntrinsicFamily family) {
    auto *space = make(Flavor::Plain, objectProto);
    if (family == IntrinsicFamily::Console) {
        deferMethod(space, "log", N::Print, 1, true);
        exports.emplace_back("console", obj(space));
        return;
    }
    if (family == IntrinsicFamily::Performance) {
        deferMethod(space, "now", N::Clock, 0, true);
        exports.emplace_back("performance", obj(space));
        return;
    }
    auto &storage = space->ensureProperties();
    storage.reserve(5);
    deferMethod(space, "isRawJSON", N::JsonIsRaw, 1);
    deferMethod(space, "parse", N::JsonParse, 2);
    deferMethod(space, "rawJSON", N::JsonRaw, 1);
    deferMethod(space, "stringify", N::JsonStringify, 3);
    space->define(propertyKey(tagSymbol), text("JSON"), false, false);
    exports.emplace_back("JSON", obj(space));
}
void Machine::installSharedBuffers(IntrinsicExports &exports) {
    const auto speciesKey = propertyKey(speciesSymbol);
    sharedBufferProto = make(Flavor::Plain, objectProto);
    auto *sab = exportFunction(exports, "SharedArrayBuffer", N::SharedBufferCtor, 1);
    getter(sharedBufferProto, "byteLength", N::SharedBufferSize);
    getter(sharedBufferProto, "maxByteLength", N::SharedBufferMax);
    getter(sharedBufferProto, "growable", N::SharedBufferGrowable);
    deferMethod(sharedBufferProto, "grow", N::SharedBufferGrow, 1);
    deferMethod(sharedBufferProto, "slice", N::SharedBufferSlice, 2);
    linkConstructor(sab, sharedBufferProto);
    getter(sab, speciesKey.c_str(), N::IteratorSelf, "[Symbol.species]");
    sharedBufferProto->define(propertyKey(tagSymbol), text("SharedArrayBuffer"), false, false);
}
void Machine::installBinary(IntrinsicExports &exports) {
    const auto speciesKey = propertyKey(speciesSymbol);
    bufferProto = make(Flavor::Plain, objectProto);
    auto *ab = exportFunction(exports, "ArrayBuffer", N::BufferCtor, 1);
    deferMethod(ab, "isView", N::IsView, 1);
    getter(bufferProto, "byteLength", N::BufferSize);
    getter(bufferProto, "maxByteLength", N::BufferMax);
    getter(bufferProto, "resizable", N::BufferResizable);
    getter(bufferProto, "detached", N::BufferDetached);
    deferMethod(bufferProto, "resize", N::BufferResize, 1);
    deferMethod(bufferProto, "slice", N::BufferSlice, 2);
    deferMethod(bufferProto, "transfer", N::BufferTransfer);
    deferMethod(bufferProto, "transferToFixedLength", N::BufferTransferFixed);
    getter(bufferProto, "immutable", N::BufferImmutable);
    deferMethod(bufferProto, "sliceToImmutable", N::BufferSliceImmutable, 2);
    deferMethod(bufferProto, "transferToImmutable", N::BufferTransferImmutable);
    linkConstructor(ab, bufferProto);
    getter(ab, speciesKey.c_str(), N::IteratorSelf, "[Symbol.species]");
    bufferProto->define(propertyKey(tagSymbol), text("ArrayBuffer"), false, false);
}
void Machine::installDataViews(IntrinsicExports &exports) {
    dataViewProto = make(Flavor::Plain, objectProto);
    getter(dataViewProto, "buffer", N::DataViewBuffer);
    getter(dataViewProto, "byteLength", N::DataViewLength);
    getter(dataViewProto, "byteOffset", N::DataViewOffset);
    using F = DataFormat;
    constexpr F order[] = {F::Int8, F::Uint8, F::Int16, F::Uint16, F::Int32, F::Uint32,
                           F::BigInt64, F::BigUint64, F::Float16, F::Float32, F::Float64};
    static_assert(std::size(order) == dataFormats.size());
    for (auto format : order) {
        auto name = "get" + std::string(dataFormats[size_t(format)].name);
        deferMethod(dataViewProto, name.c_str(), Native(int(N::DataGetFirst) + int(format)), 1);
    }
    for (auto format : order) {
        auto name = "set" + std::string(dataFormats[size_t(format)].name);
        deferMethod(dataViewProto, name.c_str(), Native(int(N::DataSetFirst) + int(format)), 2);
    }
    linkConstructor(exportFunction(exports, "DataView", N::DataViewCtor, 1), dataViewProto);
    dataViewProto->define(propertyKey(tagSymbol), text("DataView"), false, false);
}
void Machine::installTypedArrayBase() {
    const auto speciesKey = propertyKey(speciesSymbol);
    const auto tagKey = propertyKey(tagSymbol);
    auto *tp = make(Flavor::Plain, objectProto);
    auto *typedCtor = nativeFunction("TypedArray", N::AbstractTypedCtor, 0);
    deferMethod(typedCtor, "from", N::TypedFrom, 1);
    deferMethod(typedCtor, "of", N::TypedOf, 0);
    using M = TypedMethod;
    auto install = [&](M method) {
        const auto &entry = typedMethods[size_t(method)];
        deferMethod(tp, entry.name, Native(int(N::TypedMethodFirst) + int(method)), entry.arity);
    };
    getter(tp, "length", N::ViewLength);
    install(M::At);
    install(M::With);
    getter(tp, "buffer", N::ViewBuffer);
    getter(tp, "byteLength", N::ViewSize);
    getter(tp, "byteOffset", N::ViewOffset);
    deferMethod(tp, "set", N::ViewSet, 1);
    for (auto method : {M::Values, M::Keys, M::Entries, M::CopyWithin, M::Every, M::Some, M::ForEach,
                        M::Map, M::Filter, M::Reduce, M::ReduceRight, M::Fill, M::Find, M::FindIndex,
                        M::FindLast, M::FindLastIndex, M::Reverse, M::ToReversed})
        install(method);
    deferMethod(tp, "slice", N::ViewSlice, 2);
    deferMethod(tp, "subarray", N::Subarray, 2);
    for (auto method : {M::Sort, M::ToSorted, M::Join, M::ToLocaleString, M::IndexOf, M::LastIndexOf, M::Includes})
        install(method);
    linkConstructor(typedCtor, tp);
    getter(typedCtor, speciesKey.c_str(), N::IteratorSelf, "[Symbol.species]");
    tp->define("toString", intrinsicArrayToString(), false);
    tp->define(iteratorKeyName, tp->findProperty("values")->data(), false);
    getter(tp, tagKey.c_str(), N::ViewTag, "[Symbol.toStringTag]");
    typedArrayConstructor = typedCtor;
}
void Machine::installTypedArray(IntrinsicExports &exports, ElementType type) {
    globalInitializers.load(IntrinsicFamily::Binary);
    if (!typedArrayConstructor)
        installTypedArrayBase();
    const size_t i = size_t(type);
    auto *base = typedArrayConstructor->findProperty("prototype")->data().object();
    auto *proto = make(Flavor::Plain, base);
    const auto method = N(int(N::I8Ctor) + i);
    auto *constructor = exportFunction(exports, typedArrayNames[i], method, 3);
    constructor->prototype = typedArrayConstructor;
    const auto size = Value::number(elementSize(type));
    proto->define("BYTES_PER_ELEMENT", size, false, false, false);
    constructor->define("BYTES_PER_ELEMENT", size, false, false, false);
    if (type == ElementType::U8) {
        deferMethod(constructor, "fromBase64", N::Uint8FromBase64, 1);
        deferMethod(constructor, "fromHex", N::Uint8FromHex, 1);
        deferMethod(proto, "toBase64", N::Uint8ToBase64);
        deferMethod(proto, "toHex", N::Uint8ToHex);
        deferMethod(proto, "setFromBase64", N::Uint8SetFromBase64, 1);
        deferMethod(proto, "setFromHex", N::Uint8SetFromHex, 1);
    }
    linkConstructor(constructor, proto);
    typedProtos[i] = proto;
    typedConstructors[i] = constructor;
}
void Machine::installCollections(IntrinsicExports &exports) {
    const auto &iteratorKey = iteratorKeyName;
    auto tagKey = propertyKey(tagSymbol);
    auto speciesKey = propertyKey(speciesSymbol);
    for (auto [name, n] : {std::pair{"Map", N::MapCtor},
                           {"Set", N::SetCtor},
                           {"WeakMap", N::WeakMapCtor},
                           {"WeakSet", N::WeakSetCtor}}) {
        int i = int(n) - int(N::MapCtor);
        bool weak = i >= 2, set = i % 2;
        auto *p = collectionProtos[i] = make(Flavor::Plain, objectProto);
        auto *constructor = exportFunction(exports, name, n, 0);
        if (n == N::MapCtor || n == N::SetCtor)
            deferMethod(constructor, "groupBy", N::GroupMap, 2);
        auto member = [&](const char *key, Native native, int arity = 0, const char *display = nullptr) {
            auto *fn = intrinsicMethod(p, key, native, arity, display);
            fn->collectionBrand = int8_t(i);
            return fn;
        };
        member(set ? "add" : "set", N::CollectionPut, set ? 1 : 2);
        if (!set) {
            member("get", N::CollectionGet, 1);
            deferMethod(p, "getOrInsert", weak ? N::WeakMapGetOrInsert : N::MapGetOrInsert, 2);
            deferMethod(p, "getOrInsertComputed",
                        weak ? N::WeakMapGetOrInsertComputed : N::MapGetOrInsertComputed, 2);
        }
        member("has", N::CollectionHas, 1);
        member("delete", N::CollectionDelete, 1);
        if (!weak) {
            getter(constructor, speciesKey.c_str(), N::IteratorSelf, "[Symbol.species]");
            member("clear", N::CollectionClear);
            auto *f = member("size", N::CollectionSize, 0, "get size");
            auto &size = p->ensureProperties().fields.at("size");
            size.setAccessor();
            size.getter() = obj(f);
            member("forEach", N::CollectionEach, 1);
            if (set)
                installSetOperations(p);
            auto *values = member("values", N::CollectionValues);
            if (set)
                p->define("keys", obj(values), false);
            else
                member("keys", N::CollectionKeys);
            member("entries", N::CollectionEntries);
        }
        linkConstructor(constructor, p);
    }
    collectionProtos[0]->define(iteratorKey, collectionProtos[0]->findProperty("entries")->data(), false);
    collectionProtos[1]->define(iteratorKey, collectionProtos[1]->findProperty("values")->data(), false);
    const char *names[] = {"Map", "Set", "WeakMap", "WeakSet"};
    for (unsigned i = 0; i < 4; ++i)
        collectionProtos[i]->define(tagKey, text(names[i]), false, false);
}
void Machine::installMath(IntrinsicExports &exports) {
    auto *math = make(Flavor::Plain, objectProto);
    math->ensureProperties().reserve(46);
    exports.emplace_back("Math", obj(math));
    static constexpr MethodDeclaration methods[] = {
        {"min", N::Min, 2},
        {"max", N::Max, 2},
        {"abs", N::Abs, 1},
        {"floor", N::Floor, 1},
        {"ceil", N::Ceil, 1},
        {"round", N::Round, 1},
        {"sqrt", N::Sqrt, 1},
        {"acos", N::Acos, 1},
        {"asin", N::Asin, 1},
        {"atan", N::Atan, 1},
        {"atan2", N::Atan2, 2},
        {"cos", N::Cos, 1},
        {"exp", N::Exp, 1},
        {"log", N::Log, 1},
        {"pow", N::Pow, 2},
        {"sin", N::Sin, 1},
        {"tan", N::Tan, 1},
        {"trunc", N::Trunc, 1},
        {"sign", N::MathSign, 1},
        {"cosh", N::Cosh, 1},
        {"sinh", N::Sinh, 1},
        {"tanh", N::Tanh, 1},
        {"acosh", N::Acosh, 1},
        {"asinh", N::Asinh, 1},
        {"atanh", N::Atanh, 1},
        {"expm1", N::Expm1, 1},
        {"log1p", N::Log1p, 1},
        {"log2", N::Log2, 1},
        {"log10", N::Log10, 1},
        {"cbrt", N::Cbrt, 1},
        {"hypot", N::MathHypot, 2},
        {"random", N::Random},
        {"f16round", N::MathF16Round, 1},
        {"fround", N::MathFRound, 1},
        {"imul", N::MathIMul, 2},
        {"clz32", N::MathClz32, 1},
        {"sumPrecise", N::MathSumPrecise, 1},
    };
    deferMethods(math, methods);
    for (auto [name, value] : {std::pair{"E", std::exp(1.)},
                               {"LN10", std::log(10.)},
                               {"LN2", std::log(2.)},
                               {"LOG2E", std::log2(std::exp(1.))},
                               {"LOG10E", std::log10(std::exp(1.))},
                               {"PI", std::acos(-1.)},
                               {"SQRT1_2", std::sqrt(.5)},
                               {"SQRT2", std::sqrt(2.)}})
        math->define(name, Value::constant(value), false, false, false);
    math->define(propertyKey(tagSymbol), text("Math"), false, false);
}
void Machine::installReflect(IntrinsicExports &exports) {
    auto tagKey = propertyKey(tagSymbol);
    auto *reflect = make(Flavor::Plain, objectProto);
    exports.emplace_back("Reflect", obj(reflect));
    deferMethod(reflect, "apply", N::ReflectApply, 3);
    deferMethod(reflect, "construct", N::ReflectConstruct, 2);
    deferMethod(reflect, "defineProperty", N::ReflectDefine, 3);
    deferMethod(reflect, "deleteProperty", N::ReflectDelete, 2);
    deferMethod(reflect, "get", N::ReflectGet, 2);
    deferMethod(reflect, "getOwnPropertyDescriptor", N::ReflectDescribe, 2);
    deferMethod(reflect, "getPrototypeOf", N::ReflectGetPrototype, 1);
    deferMethod(reflect, "has", N::ReflectHas, 2);
    deferMethod(reflect, "isExtensible", N::ReflectIsExtensible, 1);
    deferMethod(reflect, "ownKeys", N::ReflectKeys, 1);
    deferMethod(reflect, "preventExtensions", N::ReflectPreventExtensions, 1);
    deferMethod(reflect, "set", N::ReflectSet, 3);
    deferMethod(reflect, "setPrototypeOf", N::ReflectSetPrototype, 2);
    reflect->define(tagKey, text("Reflect"), false, false);
}
void Machine::installPromise(IntrinsicExports &exports) {
    auto speciesKey = propertyKey(speciesSymbol);
    auto tagKey = propertyKey(tagSymbol);
    promisePrototype = make(Flavor::Plain, objectProto);
    auto *promise = exportFunction(exports, "Promise", N::PromiseCtor, 1);
    promiseConstructor = obj(promise);
    getter(promise, speciesKey.c_str(), N::IteratorSelf, "[Symbol.species]");
    promisePrototype->define(tagKey, text("Promise"), false, false);
    deferMethod(promisePrototype, "then", N::PromiseThen, 2);
    deferMethod(promisePrototype, "catch", N::PromiseCatch, 1);
    deferMethod(promisePrototype, "finally", N::PromiseFinally, 1);
    deferMethod(promise, "resolve", N::PromiseResolve, 1);
    deferMethod(promise, "reject", N::PromiseReject, 1);
    deferMethod(promise, "all", N::PromiseAll, 1);
    deferMethod(promise, "allSettled", N::PromiseAllSettled, 1);
    deferMethod(promise, "any", N::PromiseAny, 1);
    deferMethod(promise, "try", N::PromiseTry, 1);
    deferMethod(promise, "race", N::PromiseRace, 1);
    deferMethod(promise, "withResolvers", N::PromiseWithResolvers, 0);
    linkConstructor(promise, promisePrototype);
}
void Machine::installRegExp(IntrinsicExports &exports) {
    regexpProto = make(Flavor::Plain, objectProto);
    regexpProto->ensureProperties().reserve(20);
    regexpConstructor = nativeFunction("RegExp", N::RegExp, 2);
    exports.emplace_back("RegExp", obj(regexpConstructor));
    deferMethod(regexpConstructor, "escape", N::RegEscape, 1);
    regexpConstructor->define("prototype", obj(regexpProto), false, false, false);
    getter(regexpConstructor, propertyKey(speciesSymbol).c_str(), N::IteratorSelf, "[Symbol.species]");
    intrinsicMethod(regexpProto, replaceKey.c_str(), N::RegReplace, 2, "[Symbol.replace]");
    intrinsicMethod(regexpProto, matchKey.c_str(), N::RegMatch, 1, "[Symbol.match]");
    intrinsicMethod(regexpProto, matchAllKey.c_str(), N::RegMatchAll, 1, "[Symbol.matchAll]");
    intrinsicMethod(regexpProto, searchKey.c_str(), N::RegSearch, 1, "[Symbol.search]");
    intrinsicMethod(regexpProto, splitKey.c_str(), N::RegSplit, 2, "[Symbol.split]");
    for (auto [name, n] : {std::pair{"flags", N::RegFlags},
                           {"source", N::RegSource},
                           {"global", N::RegGlobal},
                           {"ignoreCase", N::RegIgnoreCase},
                           {"multiline", N::RegMultiline},
                           {"dotAll", N::RegDotAll},
                           {"unicode", N::RegUnicode},
                           {"unicodeSets", N::RegUnicodeSets},
                           {"sticky", N::RegSticky},
                           {"hasIndices", N::RegIndices}})
        getter(regexpProto, name, n);
    deferMethod(regexpProto, "exec", N::RegExec, 1);
    deferMethod(regexpProto, "compile", N::RegCompile, 2);
    deferMethod(regexpProto, "test", N::RegTest, 1);
    deferMethod(regexpProto, "toString", N::RegText);
    regexpProto->define("constructor", obj(regexpConstructor), false);
    if (agent.legacyRegExpStatics)
        installLegacyRegExp();
    initialRegExpExec = regexpProto->findProperty("exec");
    initialRegExpReplace = regexpProto->findProperty(replaceKey);
    initialRegExpSplit = regexpProto->findProperty(splitKey);
    initialRegExpConstructor = regexpProto->findProperty("constructor");
    initialRegExpCtorRevision = regexpConstructor->propertyRevision();
    initialRegExpRevision = regexpProto->propertyRevision();
}
void Machine::installDate(IntrinsicExports &exports) {
    dateProto = make(Flavor::Plain, objectProto);
    auto *date = exportFunction(exports, "Date", N::Date, 7);
    deferMethod(date, "now", N::DateNow);
    deferMethod(date, "parse", N::DateParse, 1);
    deferMethod(date, "UTC", N::DateUTC, 7);
    linkConstructor(date, dateProto);
    auto &properties = date->ensureProperties();
    properties.initializers = &globalInitializers;
    properties.fields.at("prototype").family = IntrinsicFamily::DatePrototype;
    globalInitializers.pending |= UINT64_C(1) << unsigned(IntrinsicFamily::DatePrototype);
}
void Machine::installDatePrototype() {
    auto &properties = dateProto->ensureProperties();
    properties.reserve(48);
    deferMethod(dateProto, "valueOf", N::DateTime);
    deferMethod(dateProto, "toString", N::DateText);
    auto *utc = intrinsicMethod(dateProto, "toUTCString", N::UTCText);
    dateProto->define("toGMTString", obj(utc), false);
    static constexpr MethodDeclaration methods[] = {
        {"toISOString", N::ISOText},
        {"toDateString", N::DateDayText},
        {"toTimeString", N::DateTimeText},
        {"toLocaleString", N::DateLocale},
        {"toLocaleDateString", N::DateLocaleDay},
        {"toLocaleTimeString", N::DateLocaleTime},
        {"getTimezoneOffset", N::GetTimezoneOffset},
        {"getTime", N::DateTime},
        {"getYear", N::GetYear},
        {"getFullYear", N::GetFullYear},
        {"getUTCFullYear", N::GetUTCFullYear},
        {"getMonth", N::GetMonth},
        {"getUTCMonth", N::GetUTCMonth},
        {"getDate", N::GetDate},
        {"getUTCDate", N::GetUTCDate},
        {"getHours", N::GetHours},
        {"getUTCHours", N::GetUTCHours},
        {"getMinutes", N::GetMinutes},
        {"getUTCMinutes", N::GetUTCMinutes},
        {"getSeconds", N::GetSeconds},
        {"getUTCSeconds", N::GetUTCSeconds},
        {"getMilliseconds", N::GetMilliseconds},
        {"getUTCMilliseconds", N::GetUTCMilliseconds},
        {"getDay", N::GetDay},
        {"getUTCDay", N::GetUTCDay},
        {"setTime", N::SetTime, 1},
        {"setMilliseconds", N::SetMilliseconds, 1},
        {"setUTCMilliseconds", N::SetUTCMilliseconds, 1},
        {"setSeconds", N::SetSeconds, 2},
        {"setUTCSeconds", N::SetUTCSeconds, 2},
        {"setMinutes", N::SetMinutes, 3},
        {"setUTCMinutes", N::SetUTCMinutes, 3},
        {"setHours", N::SetHours, 4},
        {"setUTCHours", N::SetUTCHours, 4},
        {"setDate", N::SetDate, 1},
        {"setUTCDate", N::SetUTCDate, 1},
        {"setMonth", N::SetMonth, 2},
        {"setUTCMonth", N::SetUTCMonth, 2},
        {"setYear", N::SetYear, 1},
        {"setFullYear", N::SetFullYear, 3},
        {"setUTCFullYear", N::SetUTCFullYear, 3},
        {"toJSON", N::DateJSON, 1},
    };
    deferMethods(dateProto, methods);
    auto key = propertyKey(toPrimitiveSymbol);
    intrinsicMethod(dateProto, key.c_str(), N::DatePrimitive, 1, "[Symbol.toPrimitive]");
    dateProto->findProperty(key)->writable = false;
    auto *constructor = dateProto->findProperty("constructor")->data().object();
    // The constructor is kept alive through the prototype while methods
    // are lazy. Complete its insertion order before exposing the prototype.
    auto &order = properties.order;
    std::rotate(order.begin(), order.begin() + 1, order.end());
    constructor->ensureProperties().fields.at("prototype").family = IntrinsicFamily::Ready;
}
void Machine::deferErrors() {
    using F = IntrinsicFamily;
    for (auto family : {F::Error, F::EvalError, F::RangeError, F::ReferenceError, F::SyntaxError,
                        F::TypeError, F::URIError, F::InternalError, F::AggregateError, F::SuppressedError})
        deferGlobal(errorIntrinsics[unsigned(family) - unsigned(F::Error)].name, family);
}
Object *Machine::errorPrototype(Native constructor) {
    const auto *definition = std::find_if(std::begin(errorIntrinsics), std::end(errorIntrinsics),
                                          [=](const auto &error) { return error.constructor == constructor; });
    assert(definition != std::end(errorIntrinsics));
    size_t index = size_t(definition - errorIntrinsics);
    if (!errorPrototypes[index])
        globalInitializers.load(errorFamily(index));
    return errorPrototypes[index];
}
void Machine::installError(IntrinsicFamily family, IntrinsicExports &exports) {
    const size_t index = unsigned(family) - unsigned(IntrinsicFamily::Error);
    const auto [name, constructor, arity] = errorIntrinsics[index];
    auto *prototype = index ? plain(errorPrototype(N::Error)) : make(Flavor::Plain, objectProto);
    if (!index)
        deferMethod(prototype, "toString", N::ErrorText);
    prototype->define("name", text(name), false);
    prototype->define("message", text(""), false);
    auto *function = exportFunction(exports, name, constructor, arity);
    if (index)
        function->prototype = baseErrorConstructor;
    else {
        deferMethod(function, "isError", N::ErrorIsError, 1);
        baseErrorConstructor = function;
    }
    linkConstructor(function, prototype);
    errorPrototypes[index] = prototype;
}
void Machine::installGenerators() {
    globalInitializers.load(IntrinsicFamily::FunctionConstructor);
    auto tagKey = propertyKey(tagSymbol);
    auto *asyncIter = plain(objectProto);
    intrinsicMethod(asyncIter, propertyKey(asyncIteratorSymbol).c_str(), N::IteratorSelf, 0,
                    "[Symbol.asyncIterator]");
    intrinsicMethod(asyncIter, propertyKey(asyncDisposeSymbol).c_str(), N::AsyncIteratorDispose, 0,
                    "[Symbol.asyncDispose]");
    ensureIterators();
    generatorProto = plain(iteratorBase);
    asyncGeneratorProto = plain(asyncIter);
    generatorFnProto = plain(functionProto);
    asyncGeneratorFnProto = plain(functionProto);
    asyncFnProto = plain(functionProto);
    auto initGenerator = [&](Object *proto, Object *functions, bool async) {
        deferMethod(proto, "next", async ? N::AsyncGeneratorNext : N::GeneratorNext, 1);
        deferMethod(proto, "return", async ? N::AsyncGeneratorReturn : N::GeneratorReturn, 1);
        deferMethod(proto, "throw", async ? N::AsyncGeneratorThrow : N::GeneratorThrow, 1);
        proto->define(tagKey, text(async ? "AsyncGenerator" : "Generator"), false, false);
        functions->define(tagKey, text(async ? "AsyncGeneratorFunction" : "GeneratorFunction"), false,
                          false);
        proto->define("constructor", obj(functions), false, false);
    };
    initGenerator(generatorProto, generatorFnProto, false);
    initGenerator(asyncGeneratorProto, asyncGeneratorFnProto, true);
    asyncFnProto->define(tagKey, text("AsyncFunction"), false, false);
    auto functionConstructor = [&](Object *proto, N native, const char *name) {
        auto *f = nativeFunction(name, native, 1);
        f->prototype = intrinsicFunctionConstructor.object();
        f->define("prototype", obj(proto), false, false, false);
        proto->define("constructor", obj(f), false, false);
    };
    functionConstructor(generatorFnProto, N::GeneratorFunctionCtor, "GeneratorFunction");
    functionConstructor(asyncFnProto, N::AsyncFunctionCtor, "AsyncFunction");
    functionConstructor(asyncGeneratorFnProto, N::AsyncGeneratorFunctionCtor, "AsyncGeneratorFunction");
    generatorFnProto->define("prototype", obj(generatorProto), false, false);
    asyncGeneratorFnProto->define("prototype", obj(asyncGeneratorProto), false, false);
}
} // namespace rockjs
