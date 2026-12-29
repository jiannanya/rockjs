#include "vm/agent.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/typed_array.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
namespace rockjs {
using N = Native;
namespace {
struct GlobalDeclaration {
    const char *name;
    IntrinsicFamily family;
    bool enumerable = false;
};
constexpr GlobalDeclaration functionGlobals[] = {
    {"Array", IntrinsicFamily::Arrays},
    {"Object", IntrinsicFamily::Objects},
    {"Function", IntrinsicFamily::FunctionConstructor},
    {"Iterator", IntrinsicFamily::Iterators},
    {"parseInt", IntrinsicFamily::Numbers},
    {"parseFloat", IntrinsicFamily::Numbers},
};
constexpr GlobalDeclaration valueGlobals[] = {
    {"Number", IntrinsicFamily::Numbers},
    {"Boolean", IntrinsicFamily::Booleans},
    {"String", IntrinsicFamily::Strings},
    {"Math", IntrinsicFamily::Math},
    {"Reflect", IntrinsicFamily::Reflect},
    {"Symbol", IntrinsicFamily::SymbolAndBigInt},
};
constexpr GlobalDeclaration objectGlobals[] = {
    {"BigInt", IntrinsicFamily::SymbolAndBigInt},
    {"Date", IntrinsicFamily::Date},
    {"RegExp", IntrinsicFamily::RegExp},
    {"JSON", IntrinsicFamily::Json},
    {"Proxy", IntrinsicFamily::Proxies},
    {"Map", IntrinsicFamily::Collections},
    {"Set", IntrinsicFamily::Collections},
    {"WeakMap", IntrinsicFamily::Collections},
    {"WeakSet", IntrinsicFamily::Collections},
    {"ArrayBuffer", IntrinsicFamily::Binary},
    {"SharedArrayBuffer", IntrinsicFamily::SharedBuffers},
};
constexpr GlobalDeclaration otherGlobals[] = {
    {"DataView", IntrinsicFamily::DataViews},
    {"Atomics", IntrinsicFamily::Atomics},
    {"Promise", IntrinsicFamily::Promise},
    {"WeakRef", IntrinsicFamily::WeakReferences},
    {"FinalizationRegistry", IntrinsicFamily::Finalization},
    {"DisposableStack", IntrinsicFamily::DisposableStacks},
    {"AsyncDisposableStack", IntrinsicFamily::DisposableStacks},
    {"ShadowRealm", IntrinsicFamily::ShadowRealm},
    {"console", IntrinsicFamily::Console, true},
    {"performance", IntrinsicFamily::Performance, true},
    {"scriptArgs", IntrinsicFamily::ScriptArguments, true},
};
constexpr MethodDeclaration objectMethods[] = {
    {"toString", N::ObjectText},
    {"toLocaleString", N::ObjectLocale},
    {"valueOf", N::ValueOf},
    {"hasOwnProperty", N::HasOwn, 1},
    {"isPrototypeOf", N::IsPrototypeOf, 1},
    {"propertyIsEnumerable", N::PropertyEnumerable, 1},
};
constexpr MethodDeclaration legacyObjectMethods[] = {
    {"__defineGetter__", N::DefineGetter, 2},
    {"__defineSetter__", N::DefineSetter, 2},
    {"__lookupGetter__", N::LookupGetter, 1},
    {"__lookupSetter__", N::LookupSetter, 1},
};
constexpr MethodDeclaration functionMethods[] = {
    {"call", N::Call, 1},
    {"apply", N::Apply, 2},
    {"bind", N::Bind, 1},
    {"toString", N::FunctionText},
};
constexpr MethodDeclaration globalMethods[] = {
    {"isNaN", N::CoerciveNaN, 1},
    {"isFinite", N::CoerciveFinite, 1},
    {"decodeURI", N::DecodeURI, 1},
    {"decodeURIComponent", N::DecodeURIComponent, 1},
    {"encodeURI", N::EncodeURI, 1},
    {"encodeURIComponent", N::EncodeURIComponent, 1},
    {"escape", N::Escape, 1},
    {"unescape", N::Unescape, 1},
};
constexpr MethodDeclaration arrayMethods[] = {
    {"at", N::ArrayAt, 1},
    {"with", N::ArrayWith, 2},
    {"concat", N::ArrayConcat, 1},
    {"every", N::Every, 1},
    {"some", N::Some, 1},
    {"forEach", N::ForEach, 1},
    {"map", N::Map, 1},
    {"filter", N::Filter, 1},
    {"reduce", N::Reduce, 1},
    {"reduceRight", N::ReduceRight, 1},
    {"fill", N::Fill, 1},
    {"find", N::Find, 1},
    {"findIndex", N::FindIndex, 1},
    {"findLast", N::FindLast, 1},
    {"findLastIndex", N::FindLastIndex, 1},
    {"indexOf", N::IndexOf, 1},
    {"lastIndexOf", N::LastIndexOf, 1},
    {"includes", N::ArrayIncludes, 1},
    {"join", N::Join, 1},
    {"toString", N::ArrayText},
    {"toLocaleString", N::ArrayLocale},
    {"pop", N::Pop},
    {"push", N::Push, 1},
    {"shift", N::Shift},
    {"unshift", N::Unshift, 1},
    {"reverse", N::Reverse},
    {"toReversed", N::ToReversed},
    {"sort", N::Sort, 1},
    {"toSorted", N::ToSorted, 1},
    {"slice", N::Slice, 2},
    {"splice", N::Splice, 2},
    {"toSpliced", N::ToSpliced, 2},
    {"copyWithin", N::CopyWithin, 2},
    {"flatMap", N::ArrayFlatMap, 1},
    {"flat", N::ArrayFlat},
    {"values", N::ArrayValues},
    {"keys", N::ArrayKeys},
    {"entries", N::ArrayEntries},
};
constexpr MethodDeclaration stringMethods[] = {
    {"at", N::StrAt, 1},
    {"charCodeAt", N::CharCode, 1},
    {"charAt", N::CharAt, 1},
    {"concat", N::StrConcat, 1},
    {"codePointAt", N::CodePoint, 1},
    {"isWellFormed", N::IsWellFormed},
    {"toWellFormed", N::ToWellFormed},
    {"indexOf", N::StrIndex, 1},
    {"lastIndexOf", N::StrLastIndex, 1},
    {"includes", N::Includes, 1},
    {"endsWith", N::Ends, 1},
    {"startsWith", N::Starts, 1},
    {"match", N::StrMatch, 1},
    {"matchAll", N::StrMatchAll, 1},
    {"search", N::StrSearch, 1},
    {"split", N::StrSplit, 2},
    {"substring", N::Substring, 2},
    {"substr", N::Substr, 2},
    {"slice", N::StrSlice, 2},
    {"repeat", N::Repeat, 1},
    {"replace", N::StrReplace, 2},
    {"replaceAll", N::StrReplaceAll, 2},
    {"padEnd", N::PadEnd, 1},
    {"padStart", N::PadStart, 1},
    {"trim", N::Trim},
    {"trimEnd", N::TrimEnd},
    {"trimStart", N::TrimStart},
    {"toString", N::StringText},
    {"valueOf", N::StringValue},
    {"toLowerCase", N::Lower},
    {"toUpperCase", N::Upper},
    {"toLocaleLowerCase", N::Lower},
    {"toLocaleUpperCase", N::Upper},
    {"anchor", N::StrAnchor, 1},
    {"big", N::StrBig},
    {"blink", N::StrBlink},
    {"bold", N::StrBold},
    {"fixed", N::StrFixed},
    {"fontcolor", N::StrFontcolor, 1},
    {"fontsize", N::StrFontsize, 1},
    {"italics", N::StrItalics},
    {"link", N::StrLink, 1},
    {"small", N::StrSmall},
    {"strike", N::StrStrike},
    {"sub", N::StrSub},
    {"sup", N::StrSup},
};
} // namespace
Value Machine::typeName(Value value) {
    constexpr std::array names{"undefined", "undefined", "object", "boolean", "number",
                                "string", "bigint", "symbol", "object"};
    static_assert(names.size() == size_t(Tag::Object) + 1);
    auto tag = value.tag();
    if (tag == Tag::Object) {
        if (value.object()->isHTMLDDA)
            tag = Tag::Undefined;
        else if (value.object()->callable()) {
            if (functionTypeName.is(Tag::Undefined))
                functionTypeName = text("function");
            return functionTypeName;
        }
    }
    auto &name = typeNames[size_t(tag)];
    if (name.is(Tag::Undefined))
        name = text(names[size_t(tag)]);
    return name;
}
void Machine::initialize(std::span<const std::string> args, bool testHost) {
    auto globals = [&](std::span<const GlobalDeclaration> declarations) {
        for (auto [name, family, enumerable] : declarations)
            deferGlobal(name, family, enumerable);
    };
    auto wellKnown = [&](Value Machine::*member, std::u16string_view description) {
        if (agent.root != this)
            return agent.root->*member;
        return Value::reference(Tag::Symbol, heap.makeWellKnownSymbol(description, symbolCount++));
    };
    objectProto = make(Flavor::Plain, nullptr);
    objectProto->immutablePrototype = true;
    realmRecord->objectPrototype = objectProto;
    global = make(Flavor::Plain, objectProto);
    globalInitializers = {this, [](Machine &vm, IntrinsicFamily family) { vm.loadIntrinsics(family); }};
    globalInitializers.origin = realmRecord;
    globalInitializers.materializeScriptFunction = [](Machine &vm, Property &slot) {
        vm.materializeScriptFunction(slot);
    };
    auto &globalProperties = global->ensureProperties();
    // Reserve the intrinsic descriptors before any script declares new globals.
    globalProperties.reserve(72);
    globalProperties.initializers = &globalInitializers;
    arrayProto = make(Flavor::Array, objectProto);
    auto &arrayProperties = arrayProto->ensureProperties();
    arrayProperties.initializers = &globalInitializers;
    arrayProto->deferredArrayMethods = true;
    functionProto = make(Flavor::Native, objectProto);
    objectProto->ensureProperties().reserve(12);
    functionProto->ensureProperties().reserve(13);
    functionProto->setFunctionIndex(int(N::Noop));
    functionProto->define("length", Value::number(0), false, false);
    functionProto->define("name", text(""), false, false);

    if (testHost) {
        auto *host = make(Flavor::Plain, objectProto);
        global->define("$262", obj(host), false);
        host->define("global", obj(global));
        deferMethod(host, "createRealm", N::HostCreateRealm);
        deferMethod(host, "evalScript", N::HostEvalScript, 1);
        deferMethod(host, "gc", N::HostCollectGarbage);
        installTestAgent(host);
        deferMethod(host, "detachArrayBuffer", N::HostDetachBuffer, 1);
        deferMethod(host, "codePointRange", N::HostCodePointRange, 2);
        intrinsicMethod(host, "IsHTMLDDA", N::HostHTMLDDA, 0)->isHTMLDDA = true;
    }
    for (auto name : {"caller", "arguments"}) {
        deferIntrinsic(functionProto, name, IntrinsicFamily::RestrictedAccessors, false, false);
        functionProto->dictionary()->fields.at(name).setAccessor();
    }

    // Property insertion, including placeholders for lazy families, fixes
    // the order observed by ownKeys before any family is materialized.
    deferErrors();
    globals(functionGlobals);
    deferMethods(global, globalMethods);
    global->define("Infinity", Value::constant(INFINITY), false, false, false);
    global->define("NaN", Value::constant(NAN), false, false, false);
    global->define("undefined", {}, false, false, false);
    deferMethod(global, "eval", N::Eval, 1);
    globals(valueGlobals);
    global->define("globalThis", obj(global), false);
    globals(objectGlobals);
    using E = ElementType;
    constexpr E typedOrder[] = {E::Clamped, E::I8, E::U8, E::I16, E::U16, E::I32, E::U32,
                                E::BigI64, E::BigU64, E::F16, E::F32, E::F64};
    static_assert(std::size(typedOrder) == typedArrayNames.size());
    for (auto type : typedOrder)
        deferGlobal(typedArrayNames[size_t(type)], IntrinsicFamily(unsigned(IntrinsicFamily::TypedI8) + unsigned(type)));
    initialArguments = args;
    globals(otherGlobals);
    deferMethod(global, "print", N::Print, 1, true);
    if (agent.allowHostModules)
        deferMethod(global, "__loadScript", N::StdLoadScript, 1, true);

    // Ordinary realms expose the reserved constructor slot first.
    if (!agent.quickJSCompatibility)
        deferIntrinsic(objectProto, "constructor", IntrinsicFamily::Objects, false, true);
    deferMethods(objectProto, objectMethods);
    auto *protoSet = intrinsicMethod(objectProto, "__proto__", N::ProtoSet, 1, "set __proto__");
    getter(objectProto, "__proto__", N::ProtoGet);
    objectProto->ensureProperties().fields["__proto__"].setter() = obj(protoSet);
    deferMethods(objectProto, legacyObjectMethods);
    if (agent.quickJSCompatibility)
        deferIntrinsic(objectProto, "constructor", IntrinsicFamily::Objects, false, true);
    deferMethods(functionProto, functionMethods);
    deferGetter(functionProto, "fileName", N::FunctionFileName);
    deferGetter(functionProto, "lineNumber", N::FunctionLineNumber);
    deferGetter(functionProto, "columnNumber", N::FunctionColumnNumber);
    deferIntrinsic(functionProto, "constructor", IntrinsicFamily::FunctionConstructor, false, true);

    matchSymbol = wellKnown(&Machine::matchSymbol, u"Symbol.match");
    searchSymbol = wellKnown(&Machine::searchSymbol, u"Symbol.search");
    matchKey = propertyKey(matchSymbol);
    searchKey = propertyKey(searchSymbol);
    replaceSymbol = wellKnown(&Machine::replaceSymbol, u"Symbol.replace");
    replaceKey = propertyKey(replaceSymbol);
    splitSymbol = wellKnown(&Machine::splitSymbol, u"Symbol.split");
    splitKey = propertyKey(splitSymbol);
    matchAllSymbol = wellKnown(&Machine::matchAllSymbol, u"Symbol.matchAll");
    matchAllKey = propertyKey(matchAllSymbol);
    hasInstanceSymbol = wellKnown(&Machine::hasInstanceSymbol, u"Symbol.hasInstance");
    instanceKey = propertyKey(hasInstanceSymbol);
    auto *hasInstance =
        intrinsicMethod(functionProto, instanceKey.c_str(), N::OrdinaryInstance, 1, "[Symbol.hasInstance]");
    functionProto->define(instanceKey, obj(hasInstance), false, false, false);
    unscopablesSymbol = wellKnown(&Machine::unscopablesSymbol, u"Symbol.unscopables");
    spreadableSymbol = wellKnown(&Machine::spreadableSymbol, u"Symbol.isConcatSpreadable");
    speciesSymbol = wellKnown(&Machine::speciesSymbol, u"Symbol.species");
    iteratorSymbol = wellKnown(&Machine::iteratorSymbol, u"Symbol.iterator");
    iteratorKeyName = propertyKey(iteratorSymbol);
    toPrimitiveSymbol = wellKnown(&Machine::toPrimitiveSymbol, u"Symbol.toPrimitive");
    tagSymbol = wellKnown(&Machine::tagSymbol, u"Symbol.toStringTag");
    auto tagKey = propertyKey(tagSymbol);
    if (testHost) {
        auto *host = global->findProperty("$262")->data().object();
        auto *prototype = make(Flavor::Plain, objectProto);
        auto *constructor = nativeFunction("AbstractModuleSource", N::AbstractModuleSourceCtor, 0);
        constructor->define("prototype", obj(prototype), false, false, false);
        prototype->define("constructor", obj(constructor), false);
        getter(prototype, tagKey.c_str(), N::AbstractModuleSourceTag, "[Symbol.toStringTag]");
        host->define("AbstractModuleSource", obj(constructor));
    }
    if (agent.allowHostModules)
        global->define(tagKey, text("global"), false, false);
    disposeSymbol = wellKnown(&Machine::disposeSymbol, u"Symbol.dispose");
    asyncDisposeSymbol = wellKnown(&Machine::asyncDisposeSymbol, u"Symbol.asyncDispose");
    asyncIteratorSymbol = wellKnown(&Machine::asyncIteratorSymbol, u"Symbol.asyncIterator");
}
Value Machine::intrinsicArrayValues() {
    if (arrayValuesFunction.is(Tag::Undefined))
        arrayValuesFunction = obj(nativeFunction("values", N::ArrayValues, 0));
    return arrayValuesFunction;
}
Value Machine::intrinsicArrayToString() {
    if (arrayToString.is(Tag::Undefined))
        arrayToString = obj(nativeFunction("toString", N::ArrayText, 0));
    return arrayToString;
}
bool Machine::hasDeferredArrayProperty(std::string_view key) {
    if (key == "constructor" || key == iteratorKeyName)
        return true;
    if (!key.empty() && static_cast<unsigned char>(key.front()) == 255)
        return key == propertyKey(unscopablesSymbol);
    if (key.empty())
        return false;
    constexpr auto hashName = [](std::string_view name) {
        return size_t(static_cast<unsigned char>(name.front())) * 17 +
               size_t(static_cast<unsigned char>(name.back())) * 29 + name.size() * 43;
    };
    static constexpr auto names = [hashName] {
        std::array<std::string_view, 128> slots{};
        static_assert(std::size(arrayMethods) < slots.size());
        for (auto method : arrayMethods) {
            std::string_view name = method.name;
            size_t index = hashName(name) % slots.size();
            while (!slots[index].empty())
                index = (index + 1) % slots.size();
            slots[index] = name;
        }
        return slots;
    }();
    size_t index = hashName(key) % names.size();
    while (!names[index].empty()) {
        if (names[index] == key)
            return true;
        index = (index + 1) % names.size();
    }
    return false;
}
void Machine::installArrays(IntrinsicExports &exports) {
    arrayProto->ensureProperties().reserve(std::size(arrayMethods) + 3);
    auto *constructor = nativeFunction("Array", N::Array, 1);
    arrayConstructor = obj(constructor);
    exports.emplace_back("Array", arrayConstructor);
    deferMethod(constructor, "isArray", N::IsArray, 1);
    deferMethod(constructor, "from", N::ArrayFrom, 1);
    deferMethod(constructor, "fromAsync", N::ArrayFromAsync, 1);
    deferMethod(constructor, "of", N::ArrayOf);
    constructor->define("prototype", obj(arrayProto), false, false, false);
    getter(constructor, propertyKey(speciesSymbol).c_str(), N::IteratorSelf, "[Symbol.species]");
    for (auto [name, method, arity] : arrayMethods) {
        if (method == N::ArrayText)
            arrayProto->define(name, intrinsicArrayToString(), false);
        else if (method == N::ArrayValues)
            arrayProto->define(name, intrinsicArrayValues(), false);
        else
            deferMethod(arrayProto, name, method, arity);
    }
    arrayProto->define("constructor", arrayConstructor, false);
    arrayProto->define(iteratorKeyName, arrayValuesFunction, false);
    deferIntrinsic(arrayProto, propertyKey(unscopablesSymbol), IntrinsicFamily::ArrayUnscopables, false, false);
}
void Machine::installIterators(IntrinsicExports &exports) {
    iteratorBase = make(Flavor::Plain, objectProto);
    iteratorProto = make(Flavor::Plain, iteratorBase);
    iteratorHelperProto = plain(iteratorBase);
    iteratorWrapperProto = plain(iteratorBase);
    iteratorCtor = exportFunction(exports, "Iterator", N::IteratorCtor, 0);
    deferMethod(iteratorCtor, "concat", N::IteratorConcat);
    deferMethod(iteratorCtor, "from", N::IteratorFrom, 1);
    deferMethod(iteratorCtor, "zip", N::IteratorZip, 1);
    deferMethod(iteratorCtor, "zipKeyed", N::IteratorZipKeyed, 1);
    iteratorCtor->define("prototype", obj(iteratorBase), false, false, false);
    static constexpr MethodDeclaration methods[] = {
        {"drop", N::IteratorDrop, 1},
        {"filter", N::IteratorFilter, 1},
        {"flatMap", N::IteratorFlatMap, 1},
        {"map", N::IteratorMap, 1},
        {"take", N::IteratorTake, 1},
        {"every", N::IteratorEvery, 1},
        {"find", N::IteratorFind, 1},
        {"forEach", N::IteratorForEach, 1},
        {"some", N::IteratorSome, 1},
        {"reduce", N::IteratorReduce, 1},
        {"toArray", N::IteratorToArray},
    };
    deferMethods(iteratorBase, methods);
    deferMethod(iteratorHelperProto, "next", N::IteratorHelperNext);
    deferMethod(iteratorHelperProto, "return", N::IteratorHelperReturn);
    deferMethod(iteratorWrapperProto, "next", N::IteratorWrapperNext);
    deferMethod(iteratorWrapperProto, "return", N::IteratorWrapperReturn);
    deferMethod(iteratorProto, "next", N::ArrayIteratorNext);
    intrinsicMethod(iteratorBase, iteratorKeyName.c_str(), N::IteratorSelf, 0, "[Symbol.iterator]");
    auto tagKey = propertyKey(tagSymbol);
    auto iteratorAccessor = [&](const std::string &key, const char *name, Native get, Native set) {
        std::string display = std::string("set ") + name;
        auto *setter = intrinsicMethod(iteratorBase, key.c_str(), set, 1, display.c_str());
        getter(iteratorBase, key.c_str(), get, name);
        iteratorBase->findProperty(key)->setter() = obj(setter);
    };
    if (agent.quickJSCompatibility) {
        auto &property = iteratorBase->defineDictionaryProperty("constructor", {}, false);
        property.setAccessor();
        property.getter() = obj(nativeFunction("", N::IteratorCtorGet, 0));
        property.setter() = obj(nativeFunction("", N::IteratorCtorSet, 0));
    } else {
        iteratorAccessor("constructor", "constructor", N::IteratorCtorGet, N::IteratorCtorSet);
    }
    iteratorAccessor(tagKey, "[Symbol.toStringTag]", N::IteratorTagGet, N::IteratorTagSet);
    iteratorProto->define(tagKey, text("Array Iterator"), false, false);
    iteratorHelperProto->define(tagKey, text("Iterator Helper"), false, false);
    intrinsicMethod(iteratorBase, propertyKey(disposeSymbol).c_str(), N::IteratorDispose, 0,
                    "[Symbol.dispose]");
}
void Machine::installSymbolAndBigInt(IntrinsicExports &exports) {
    bigProto = make(Flavor::Plain, objectProto);
    symbolProto = make(Flavor::Plain, objectProto);
    auto *big = exportFunction(exports, "BigInt", N::BigIntFn, 1);
    deferMethod(big, "asUintN", N::BigIntAsUintN, 2);
    deferMethod(big, "asIntN", N::BigIntAsIntN, 2);
    auto *sym = exportFunction(exports, "Symbol", N::SymbolFn, 0);
    deferMethod(sym, "for", N::SymbolFor, 1);
    deferMethod(sym, "keyFor", N::SymbolKeyFor, 1);
    sym->define("toPrimitive", toPrimitiveSymbol, false, false, false);
    sym->define("iterator", iteratorSymbol, false, false, false);
    sym->define("match", matchSymbol, false, false, false);
    sym->define("matchAll", matchAllSymbol, false, false, false);
    sym->define("replace", replaceSymbol, false, false, false);
    sym->define("search", searchSymbol, false, false, false);
    sym->define("split", splitSymbol, false, false, false);
    sym->define("toStringTag", tagSymbol, false, false, false);
    sym->define("isConcatSpreadable", spreadableSymbol, false, false, false);
    sym->define("hasInstance", hasInstanceSymbol, false, false, false);
    sym->define("species", speciesSymbol, false, false, false);
    sym->define("unscopables", unscopablesSymbol, false, false, false);
    sym->define("asyncIterator", asyncIteratorSymbol, false, false, false);
    sym->define("dispose", disposeSymbol, false, false, false);
    sym->define("asyncDispose", asyncDisposeSymbol, false, false, false);
    auto tagKey = propertyKey(tagSymbol);
    deferMethod(bigProto, "toString", N::BigText);
    deferMethod(bigProto, "valueOf", N::BigValue);
    deferMethod(bigProto, "toLocaleString", N::BigLocale);
    linkConstructor(big, bigProto);
    bigProto->define(tagKey, text("BigInt"), false, false);
    deferMethod(symbolProto, "toString", N::SymbolText);
    deferMethod(symbolProto, "valueOf", N::SymbolValue);
    getter(symbolProto, "description", N::SymbolDescription);
    linkConstructor(sym, symbolProto);
    auto primitiveKey = propertyKey(toPrimitiveSymbol);
    auto *symbolValue =
        intrinsicMethod(symbolProto, primitiveKey.c_str(), N::SymbolValue, 1, "[Symbol.toPrimitive]");
    symbolProto->define(primitiveKey, obj(symbolValue), false, false);
    symbolProto->define(tagKey, text("Symbol"), false, false);
}

void Machine::installNumbers(IntrinsicExports &exports) {
    numberProto = heap.make<BoxedPrimitive>(objectProto, Value::number(0));
    auto *num = exportFunction(exports, "Number", N::Number, 1);
    num->ensureProperties().reserve(17);
    for (auto [name, n] : {std::pair{"parseInt", N::ParseInt}, {"parseFloat", N::ParseFloat}}) {
        auto *f = nativeFunction(name, n, n == N::ParseInt ? 2 : 1);
        exports.emplace_back(name, obj(f));
        num->define(name, obj(f), false);
    }
    deferMethod(num, "isNaN", N::IsNaN, 1);
    deferMethod(num, "isFinite", N::IsFinite, 1);
    deferMethod(num, "isInteger", N::IsInteger, 1);
    deferMethod(num, "isSafeInteger", N::IsSafeInteger, 1);
    for (auto [name, value] : {std::pair{"MAX_VALUE", std::numeric_limits<double>::max()},
                               {"MIN_VALUE", std::numeric_limits<double>::denorm_min()},
                               {"NaN", double(NAN)},
                               {"NEGATIVE_INFINITY", -INFINITY},
                               {"POSITIVE_INFINITY", INFINITY},
                               {"EPSILON", std::numeric_limits<double>::epsilon()},
                               {"MAX_SAFE_INTEGER", 9007199254740991.0},
                               {"MIN_SAFE_INTEGER", -9007199254740991.0}})
        num->define(name, Value::constant(value), false, false, false);
    deferMethod(numberProto, "toExponential", N::ToExponential, 1);
    deferMethod(numberProto, "toFixed", N::ToFixed, 1);
    deferMethod(numberProto, "toPrecision", N::ToPrecision, 1);
    deferMethod(numberProto, "toString", N::NumberText, 1);
    deferMethod(numberProto, "toLocaleString", N::NumberLocale);
    deferMethod(numberProto, "valueOf", N::NumberValue);
    linkConstructor(num, numberProto);
}

void Machine::installBooleans(IntrinsicExports &exports) {
    booleanProto = heap.make<BoxedPrimitive>(objectProto, Value::boolean(false));
    deferMethod(booleanProto, "toString", N::BooleanText);
    deferMethod(booleanProto, "valueOf", N::BooleanValue);
    linkConstructor(exportFunction(exports, "Boolean", N::Boolean, 1), booleanProto);
}

void Machine::installStrings(IntrinsicExports &exports) {
    // Only this empty prototype may lose its length property. String
    // instances and primitive accesses keep their virtual fixed properties.
    using Properties = BoxedPrimitive::Properties;
    const auto properties = agent.quickJSCompatibility ? Properties::Ordinary : Properties::Automatic;
    stringProto = heap.make<BoxedPrimitive>(objectProto, text(""), properties);
    stringProto->ensureProperties().reserve(std::size(stringMethods) + 6);
    if (agent.quickJSCompatibility)
        stringProto->define("length", Value::number(0), false, false, true);
    auto *constructor = nativeFunction("String", N::String, 1);
    exports.emplace_back("String", obj(constructor));
    deferMethod(constructor, "fromCharCode", N::FromCharCode, 1);
    deferMethod(constructor, "fromCodePoint", N::FromCodePoint, 1);
    deferMethod(constructor, "raw", N::StrRaw, 1);
    constructor->define("prototype", obj(stringProto), false, false, false);
    for (auto [name, method, arity] : stringMethods) {
        deferMethod(stringProto, name, method, arity);
        if (method == N::TrimEnd || method == N::TrimStart) {
            const auto *alias = method == N::TrimEnd ? "trimRight" : "trimLeft";
            stringProto->define(alias, stringProto->findProperty(name)->data(), false);
        }
    }
    stringProto->define("constructor", obj(constructor), false);
    deferMethod(stringProto, "normalize", N::StrNormalize);
    deferMethod(stringProto, "localeCompare", N::StrLocaleCompare, 1);
    intrinsicMethod(stringProto, iteratorKeyName.c_str(), N::StringValues, 0, "[Symbol.iterator]");
}
} // namespace rockjs
