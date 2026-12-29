#include "runtime/host_callable.hpp"
#include "runtime/object_payload.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>
namespace rockjs {
Value Machine::makeHostFunction(std::string name, int arity, HostCallable *callback, bool constructor) {
    auto *function = make(Flavor::Native, functionProto);
    const auto id = constructor ? Native::HostConstructor : Native::HostCallback;
    payload<NativeObject>(function) = {std::move(name), arity, int(id), realmRecord, callback};
    if (constructor) {
        auto *prototype = plain(objectProto);
        prototype->define("constructor", obj(function), false);
        function->define("prototype", obj(prototype), false, true, false);
    }
    return obj(function);
}
Value Machine::functionText(Value receiver) {
    if (!receiver.is(Tag::Object) || !receiver.object()->callable())
        error("TypeError", "Function.prototype.toString requires a callable receiver");
    auto *function = receiver.object();
    if (function->flavor == Flavor::Function) {
        const auto &code = program.functions[function->functionIndex()];
        const auto &source = code.source;
        if (source.text) {
            auto &cached = functionSources[function->functionIndex()];
            if (cached.function == function->functionIndex())
                return cached.text;
            std::string scratch;
            const auto bytes = source.text->slice(source, scratch);
            // A string can outlive both its function and its source slot.
            auto result = code.recyclable ? text(bytes) : programText(bytes, &scratch);
            cached = {function->functionIndex(), result};
            return result;
        }
    }
    const auto *native = payloadIf<NativeObject>(function);
    std::string result = "function ";
    // QuickJS observes the current name of callables without source, including
    // bound functions, proxies and native functions with a redefined name.
    if (!program.keepSource || agent.quickJSCompatibility) {
        auto name = get(receiver, "name");
        if (!name.is(Tag::Undefined))
            result += key(name);
    } else if (native)
        result += native->initialName;
    result += "() {\n    [native code]\n}";
    return text(result);
}
Value Machine::functionLocation(Native property, Value receiver) {
    if (!receiver.is(Tag::Object) || receiver.object()->flavor != Flavor::Function)
        return {};
    const auto &code = program.functions[receiver.object()->functionIndex()];
    const auto line = code.source.line & ~FunctionSource::generatedName;
    if (!line)
        return {};
    switch (property) {
    case Native::FunctionLineNumber:
        return Value::number(line);
    case Native::FunctionColumnNumber:
        return Value::number(code.source.column);
    default:
        return text(code.source.line & FunctionSource::generatedName ? "<input>" : program.sourceFile(code.origin));
    }
}
Value Machine::bindFunction(Value fn, std::span<const Value> args) {
    if (!fn.is(Tag::Object) || !fn.object()->callable())
        error("TypeError", "invalid bind target");
    // The compatibility path uses the intrinsic prototype directly. In
    // particular, it must not invoke a target proxy's getPrototypeOf trap.
    auto *result = make(Flavor::Bound, agent.quickJSCompatibility ? functionProto : getPrototype(fn.object()));
    auto &bound = payload<BoundObject>(result);
    bound.target = fn;
    if (!args.empty()) {
        bound.receiver = args.front();
        bound.arguments.assign(args.begin() + 1, args.end());
    }
    double length = 0;
    if (ownDescriptor(fn.object(), "length")) {
        auto v = get(fn, "length");
        if (v.is(Tag::Number))
            length = std::max(0., std::trunc(v.asNumber()) - bound.arguments.size());
    }
    result->define("length", Value::constant(length), false, false);
    auto name = get(fn, "name");
    std::u16string display = u"bound ";
    if (name.is(Tag::String))
        display += name.string();
    result->define("name", string(std::move(display)), false, false);
    return obj(result);
}
bool Machine::inheritsFrom(Object *object, Object *prototype) {
    for (auto *p = object; (p = p->flavor == Flavor::Proxy ? getPrototype(p) : p->prototype);)
        if (p == prototype)
            return true;
    return false;
}
std::optional<bool> Machine::fastInstance(Value value, Value fn) {
    if (!fn.is(Tag::Object) || fn.object()->flavor != Flavor::Function ||
        !usesCurrentRealm(fn.object()) || fn.object()->prototype != functionProto ||
        frames.size() > 256 || protectedDepth > 256)
        return {};
    auto *ctor = fn.object();
    const bool object = value.is(Tag::Object);
    if (!ctor->dictionary()) {
        // A fresh function inherits the built-in predicate. It needs a prototype
        // only if the left operand can have an object prototype chain.
        if (!object)
            return false;
        return {};
    }
    const auto identity = reinterpret_cast<uintptr_t>(ctor);
    auto &entry = instanceChecks[(identity >> 4) ^ (identity >> 10)];
    const auto revision = ctor->propertyRevision();
    if (entry.constructor != ctor || entry.revision != revision)
        entry = {ctor, revision, !ctor->findProperty(instanceKey)};
    if (!entry.inherits)
        return {};
    if (!object)
        return false;
    const auto &state = payload<FunctionObject>(ctor);
    if (!state.prototype || state.prototype->isAccessor() || !state.prototype->data().is(Tag::Object))
        return {};
    const auto *prototype = state.prototype->data().object();
    for (auto *current = value.object(); current;) {
        // Proxy prototype traps run through the general instanceof operation.
        if (current->flavor == Flavor::Proxy)
            return {};
        current = current->prototype;
        if (current == prototype)
            return true;
    }
    return false;
}
bool Machine::ordinaryInstance(Value value, Value fn) {
    if (!fn.is(Tag::Object) || !fn.object()->callable())
        return false;
    if (payloadIf<BoundObject>(fn.object()))
        return truth(binary(Operator::Instance, value, payload<BoundObject>(fn.object()).target));
    if (!value.is(Tag::Object))
        return false;
    auto proto = get(fn, "prototype");
    if (!proto.is(Tag::Object))
        error("TypeError", "invalid prototype");
    return inheritsFrom(value.object(), proto.object());
}
} // namespace rockjs
