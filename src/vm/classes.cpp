#include "frontend/lexer.hpp"
#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include "vm/modules.hpp"

namespace rockjs {

bool Machine::constructible(Value value) {
    while (value.is(Tag::Object) && value.object()->flavor == Flavor::Bound)
        value = payload<BoundObject>(value.object()).target;
    if (!value.is(Tag::Object))
        return false;
    Object *fn = value.object();
    if (auto *state = payloadIf<FunctionObject>(fn))
        return state->constructible;
    if (auto *state = payloadIf<ProxyObject>(fn))
        return state->constructible;
    if (fn->flavor != Flavor::Native)
        return false;
    using N = Native;
    auto id = N(fn->functionIndex());
    return (id >= N::Object && id <= N::ReferenceError) || id == N::SymbolFn || id == N::BigIntFn ||
           id == N::SyntaxError || id == N::InternalError ||
           id == N::Date || id == N::RegExp || isDynamicFunctionConstructor(id) ||
           id == N::AggregateError || id == N::DataViewCtor ||
           (id >= N::BufferCtor && id <= N::AbstractTypedCtor) ||
           (id >= N::MapCtor && id <= N::WeakSetCtor) || id == N::PromiseCtor || id == N::WeakRefCtor ||
           id == N::FinalizationCtor || id == N::IteratorCtor || id == N::SharedBufferCtor || id == N::ProxyCtor ||
           id == N::SuppressedError || id == N::DisposableCtor || id == N::AsyncDisposableCtor || id == N::WorkerCtor ||
           id == N::ShadowRealmCtor || id == N::AbstractModuleSourceCtor || id == N::HostConstructor;
}

Value Machine::constructParent(Value ctor, Object *target, std::span<const Value> args) {
    auto *parent = ctor.object()->prototype;
    if (!parent || !constructible(obj(parent)))
        error("TypeError", "invalid super constructor");
    return constructWithTarget(obj(parent), target, args);
}

Machine &Machine::constructorRealm(Object *constructor) {
    while (true) {
        if (auto *bound = payloadIf<BoundObject>(constructor))
            constructor = bound->target.object();
        else if (auto *proxy = payloadIf<ProxyObject>(constructor)) {
            if (!proxy->handler.is(Tag::Object))
                error("TypeError", "revoked proxy");
            constructor = proxy->target.object();
        } else {
            auto *realm = functionRealm(constructor);
            return realm ? *realm : *this;
        }
    }
}

Object *Machine::prototypeFromConstructor(Object *constructor, Native fallback) {
    auto prototype = get(obj(constructor), "prototype");
    if (prototype.is(Tag::Object))
        return prototype.object();
    return constructorRealm(constructor).intrinsicPrototype(fallback);
}

Object *Machine::intrinsicPrototype(Native constructor) {
    using N = Native;
    using Family = IntrinsicFamily;
    auto load = [&](Family family, Object *&prototype) {
        if (!prototype)
            globalInitializers.load(family);
        return prototype;
    };
    switch (constructor) {
    case N::Object: return objectProto;
    case N::Array: return arrayProto;
    case N::FunctionCtor: return functionProto;
    case N::Number: return primitivePrototype(Tag::Number);
    case N::String: return primitivePrototype(Tag::String);
    case N::Boolean: return primitivePrototype(Tag::Boolean);
    case N::Error:
    case N::TypeError:
    case N::RangeError:
    case N::EvalError:
    case N::URIError:
    case N::ReferenceError:
    case N::SyntaxError:
    case N::InternalError:
    case N::AggregateError:
    case N::SuppressedError:
        return errorPrototype(constructor);
    case N::DisposableCtor: return load(Family::DisposableStacks, disposableStackPrototype);
    case N::AsyncDisposableCtor: return load(Family::DisposableStacks, asyncDisposableStackPrototype);
    case N::RegExp: return load(Family::RegExp, regexpProto);
    case N::Date:
        globalInitializers.load(Family::Date);
        globalInitializers.load(Family::DatePrototype);
        return dateProto;
    case N::WorkerCtor: return workerPrototype;
    case N::ShadowRealmCtor: return load(Family::ShadowRealm, shadowRealmPrototype);
    case N::SharedBufferCtor: return load(Family::SharedBuffers, sharedBufferProto);
    case N::BufferCtor: return load(Family::Binary, bufferProto);
    case N::DataViewCtor: return load(Family::DataViews, dataViewProto);
    case N::PromiseCtor: return load(Family::Promise, promisePrototype);
    case N::WeakRefCtor: return load(Family::WeakReferences, weakRefProto);
    case N::FinalizationCtor: return load(Family::Finalization, finalizationProto);
    case N::IteratorCtor: return load(Family::Iterators, iteratorBase);
    case N::MapCtor:
    case N::SetCtor:
    case N::WeakMapCtor:
    case N::WeakSetCtor:
        return load(Family::Collections, collectionProtos[unsigned(constructor) - unsigned(N::MapCtor)]);
    case N::GeneratorFunctionCtor:
    case N::AsyncFunctionCtor:
    case N::AsyncGeneratorFunctionCtor:
        if (!generatorFnProto)
            installGenerators();
        return constructor == N::AsyncFunctionCtor ? asyncFnProto
               : constructor == N::GeneratorFunctionCtor ? generatorFnProto : asyncGeneratorFnProto;
    default:
        if (constructor >= N::I8Ctor && constructor <= N::BigU64Ctor) {
            auto type = unsigned(constructor) - unsigned(N::I8Ctor);
            return load(Family(unsigned(Family::TypedI8) + type), typedProtos[type]);
        }
        return nullptr;
    }
}

Value Machine::constructWithTarget(Value constructor, Object *target, std::span<const Value> args) {
    Object *parent = constructor.object();
    std::vector<Value> boundArgs;
    while (parent->flavor == Flavor::Bound) {
        auto &bound = payload<BoundObject>(parent);
        auto joined = bound.arguments;
        joined.insert(joined.end(), args.begin(), args.end());
        if (target == parent)
            target = bound.target.object();
        parent = bound.target.object();
        boundArgs.swap(joined);
        args = boundArgs;
    }
    if (parent->flavor == Flavor::Proxy)
        return proxyCall(parent, {}, args, target);
    const auto native = Native(parent->functionIndex());
    if (parent->flavor == Flavor::Function || native == Native::ProxyCtor ||
        (native >= Native::Number && native <= Native::Boolean) || native == Native::WeakRefCtor ||
        isDynamicFunctionConstructor(native) ||
        (native >= Native::I8Ctor && native <= Native::BigU64Ctor) ||
        (native >= Native::MapCtor && native <= Native::WeakSetCtor) ||
        native == Native::DataViewCtor || native == Native::BufferCtor ||
        native == Native::SharedBufferCtor || native == Native::Date || native == Native::RegExp ||
        native == Native::IteratorCtor || native == Native::PromiseCtor ||
        native == Native::FinalizationCtor || native == Native::SuppressedError ||
        native == Native::DisposableCtor || native == Native::AsyncDisposableCtor || native == Native::HostConstructor)
        return callOne(obj(parent), {}, args, true, target);
    auto *prototype = prototypeFromConstructor(target, native);
    if (native == Native::Object && parent != target)
        return obj(plain(prototype ? prototype : objectProto));
    Value instance = callOne(obj(parent), {}, args, true);
    if (instance.is(Tag::Object) && prototype)
        instance.object()->prototype = prototype;
    return instance;
}

void Machine::createClass(Value parent, Value ctor, bool derived, int name, Value nameKey) {
    Object *fn = ctor.object(), *base = objectProto;
    if (derived) {
        base = nullptr;
        if (!parent.is(Tag::Null)) {
            if (!constructible(parent))
                error("TypeError", "class extends an invalid constructor");
            Value proto = get(parent, "prototype");
            if (!proto.is(Tag::Null) && !proto.is(Tag::Object))
                error("TypeError", "invalid superclass prototype");
            if (proto.is(Tag::Object))
                base = proto.object();
            fn->prototype = parent.object();
        }
    }
    auto *prototype = plain(base);
    auto &state = payload<FunctionObject>(fn);
    state.propertiesPending = false;
    fn->define("length", Value::number(program.functions[fn->functionIndex()].params), false, false, true);
    fn->define("name", name < 0 ? functionNameFromKey(nameKey) : text(program.strings[name]), false,
               false, true);
    fn->define("prototype", obj(prototype), false, false, false);
    prototype->define("constructor", ctor, false, true, true);
    state.prototype = fn->findProperty("prototype");
    state.classState = std::make_unique<ClassState>();
    state.classState->home = prototype;
}

Value Machine::functionNameFromKey(Value input, std::string_view prefix) {
    if (prefix.empty() && input.is(Tag::String))
        return input;
    if (!input.is(Tag::Symbol))
        return text(std::string(prefix) + key(input));
    const auto &symbol = *static_cast<Symbol *>(input.cell());
    auto name = utf16(prefix);
    if (symbol.privateName)
        name += symbol.description();
    else if (symbol.defined) {
        name += u'[';
        name += symbol.description();
        name += u']';
    }
    return string(std::move(name));
}

void Machine::installHome(Object *home, Value input, Value method, ClassMemberKind kind) {
    auto &fn = payload<FunctionObject>(method.object());
    fn.classState = std::make_unique<ClassState>();
    fn.classState->home = home;
    if (kind != ClassMemberKind::Block && kind != ClassMemberKind::Field) {
        std::string_view prefix;
        if (kind == ClassMemberKind::Getter)
            prefix = "get ";
        if (kind == ClassMemberKind::Setter)
            prefix = "set ";
        method.object()->define("name", functionNameFromKey(input, prefix), false, false, true);
    }
}
void Machine::addClassMember(Value ctor, Value input, Value method, ClassMemberKind kind,
                             bool isStatic) {
    auto &state = payload<FunctionObject>(ctor.object());
    Object *home = isStatic ? ctor.object() : state.classState->home;
    auto key = propertyKey(input);
    installHome(home, input, method, kind);
    if (isPrivateKey(key) || kind == ClassMemberKind::Block || kind == ClassMemberKind::Field) {
        // In the QuickJS dialect a method or getter makes its brand visible
        // to later computed keys before that brand is ready to be tested.
        if (program.quickJSCompatibility && isPrivateKey(key) &&
            (kind == ClassMemberKind::Method || kind == ClassMemberKind::Getter))
            static_cast<Symbol *>(input.cell())->pendingPrivateBrand = true;
        state.classState->elements.push_back({kind, isStatic, std::move(key), method});
        return;
    }
    Value skip = Value::empty(), yes = Value::boolean(true), no = Value::boolean(false);
    if (kind == ClassMemberKind::Method)
        applyDescriptor(home, key, {no, yes, method, yes, skip, skip});
    else
        applyDescriptor(home, key,
                        {no, yes, skip, skip, kind == ClassMemberKind::Getter ? method : skip,
                         kind == ClassMemberKind::Setter ? method : skip});
}

Property *Machine::privateProperty(Value receiver, const std::string &key) {
    if (!receiver.is(Tag::Object))
        return nullptr;
    auto *store = receiver.object()->dictionary();
    if (!store || !store->privateFields)
        return nullptr;
    auto it = store->privateFields->find(key);
    return it == store->privateFields->end() ? nullptr : &it->second;
}

void Machine::initializeClass(Value ctor, Value receiver, bool isStatic) {
    auto &elements = payload<FunctionObject>(ctor.object()).classState->elements;
    // All computed keys are complete. Static initializers can already test
    // both static and instance brands, even before the first instance exists.
    if (isStatic && program.quickJSCompatibility) {
        for (const auto &el : elements)
            if (isPrivateKey(el.key))
                static_cast<Symbol *>(symbolKeys.at(el.key).cell())->pendingPrivateBrand = false;
    }
    for (bool fields : {false, true}) {
        for (const auto &el : elements) {
            if (el.isStatic != isStatic)
                continue;
            bool field = el.kind == ClassMemberKind::Field;
            bool block = el.kind == ClassMemberKind::Block;
            if (fields != (field || block))
                continue;
            auto value = el.function;
            if (fields) {
                if (field && !program.functions[el.function.object()->functionIndex()].parameterSlots.empty()) {
                    auto name = keyValue(el.key);
                    value = call(el.function, receiver, {&name, 1});
                } else
                    value = call(el.function, receiver, {});
            }
            if (block)
                continue;
            if (isPrivateKey(el.key)) {
                auto *object = receiver.object();
                if (object->flavor == Flavor::ModuleNamespace && static_cast<ModuleNamespace *>(object)->isDeferred())
                    error("TypeError", "cannot add a private element to a deferred module namespace");
                auto &storage = object->ensureProperties().privateFields;
                if (!storage)
                    storage = std::make_unique<std::unordered_map<std::string, Property>>();
                auto [it, fresh] = storage->try_emplace(el.key);
                auto &p = it->second;
                bool getter = el.kind == ClassMemberKind::Getter,
                     setter = el.kind == ClassMemberKind::Setter;
                if (!fresh && !(p.isAccessor() && ((getter && !p.getter().is(Tag::Object)) ||
                                               (setter && !p.setter().is(Tag::Object)))))
                    error("TypeError", "private element already installed");
                p.setAccessor(getter || setter);
                p.writable = field;
                if (getter)
                    p.getter() = value;
                else if (setter)
                    p.setter() = value;
                else
                    p.data() = value;
            } else {
                auto yes = Value::boolean(true), skip = Value::empty();
                applyDescriptor(receiver.object(), el.key, {yes, yes, value, yes, skip, skip});
            }
        }
    }
}
} // namespace rockjs
