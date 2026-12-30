#include "frontend/lexer.hpp"
#include "platform/stack_budget.hpp"
#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>
#include <unordered_set>
#include <utility>

namespace rockjs {
// A handler getter or trap can revoke the proxy and trigger a nested collection.
// Keep the captured target and handler alive through the invariant checks.
struct Machine::ProxyTrap {
    struct Scope {
        int &depth;
        explicit Scope(int &d) : depth(d) {
            ++depth;
        }
        ~Scope() {
            --depth;
        }
    } scope;
    Machine &vm;
    Value target, handler, method;
    ProxyTrap(Machine &vm, Object *proxy, std::string_view name) : scope(vm.protectedDepth), vm(vm) {
        vm.checkNativeStack();
        const auto &slots = payload<ProxyObject>(proxy);
        target = slots.target;
        handler = slots.handler;
        if (!handler.is(Tag::Object))
            vm.error("TypeError", "revoked proxy");
        // Most handlers have just one trap. Read its current value
        // without hashing the name, even when the function has changed.
        auto *object = handler.object();
        const auto *shape = object->shape();
        if (shape && shape->size && shape->key == name)
            method = object->elements[shape->size - 1];
        else {
            const auto *slot = shape ? object->readShapedField(name) : nullptr;
            method = slot ? *slot : vm.get(handler, std::string(name));
        }
        if (!method.nullish() && (!method.is(Tag::Object) || !method.object()->callable()))
            vm.error("TypeError", "proxy trap is not callable");
    }
    template <size_t required> static const Code *simpleTrap(Machine &vm, Value method) {
        auto *function = method.object();
        if (function->flavor != Flavor::Function || !vm.usesCurrentRealm(function))
            return nullptr;
        const auto &code = scriptBody(function);
        const auto &args = code.parameterSlots;
        if (code.instructions.empty() || code.needsLowering || code.async || code.generator ||
            code.needsArguments || code.evalCode || code.escapes || code.parameterDefaults ||
            code.restSlot >= 0 ||
            (code.functionKind != FunctionKind::Method && code.functionKind != FunctionKind::Ordinary) ||
            args.size() < required || args.size() > required + 1)
            return nullptr;
        if (args[0] == args[1] || (args.size() >= 3 && (args[2] == args[0] || args[2] == args[1])))
            return nullptr;
        if constexpr (required == 3) {
            if (args.size() == 4 && (args[3] == args[0] || args[3] == args[1] || args[3] == args[2]))
                return nullptr;
        }
        return &code;
    }
    static bool forwardsWrite(Machine &vm, Value method) {
        auto *function = method.object();
        if (function->flavor != Flavor::Function)
            return false;
        auto &state = payload<FunctionObject>(function);
        if (state.directProxyWrite)
            return vm.usesCurrentRealm(function);
        const auto *code = simpleTrap<3>(vm, method);
        if (!code || code->instructions.size() < 6)
            return false;
        const auto &ops = code->instructions;
        for (int i = 0; i < 3; ++i)
            if (ops[i].op != Op::Load || ops[i].a || ops[i].b != code->parameterSlots[i])
                return false;
        state.directProxyWrite = ops[3].op == Op::SetDrop && ops[4].op == Op::Boolean && ops[4].a == 1 &&
                                 ops[5].op == Op::Return && !ops[5].a;
        return state.directProxyWrite;
    }
    // Prove that the complete trap is a read of target[key] or a call to
    // the intrinsic Reflect.get with the original arguments. Never invoke
    // an accessor while testing a candidate or assume a global is immutable.
    static bool forwardsRead(Machine &vm, Value method, bool allowGlobal) {
        auto reflectGet = [&](Value fn) {
            return fn.is(Tag::Object) && fn.object()->flavor == Flavor::Native &&
                   fn.object()->functionIndex() == int(Native::ReflectGet) &&
                   vm.usesCurrentRealm(fn.object());
        };
        auto *function = method.object();
        if (function->flavor != Flavor::Function)
            return reflectGet(method);
        auto &state = payload<FunctionObject>(function);
        if (state.directProxyRead)
            return vm.usesCurrentRealm(function);
        const auto *code = simpleTrap<2>(vm, method);
        if (!code)
            return false;
        const auto &args = code->parameterSlots;
        const auto &ops = code->instructions;
        auto returns = [&](size_t pc) {
            return pc < ops.size() && ops[pc].op == Op::Return && !ops[pc].a;
        };
        if (ops[0].op == Op::IndexLocals) {
            state.directProxyRead = ops[0].a == args[0] && ops[0].b == args[1] && returns(1);
            return state.directProxyRead;
        }
        // Reflect or its get property may be rebound between two accesses.
        if (!allowGlobal || ops.size() < args.size() + 3 || ops[0].op != Op::Global ||
            ops[1].op != Op::GetMethodNamed)
            return false;
        for (size_t i = 0; i < args.size(); ++i)
            if (ops[i + 2].op != Op::Load || ops[i + 2].a || ops[i + 2].b != args[i])
                return false;
        const auto call = ops[args.size() + 2];
        if (call.a != int(args.size()) ||
            (call.op != Op::TailCall && (call.op != Op::Call || !returns(args.size() + 3))))
            return false;
        const auto global = ops[0].a;
        if (vm.hasDynamicGlobals) {
            for (auto *scope = vm.functionEnvironment(function); scope; scope = scope->parent)
                if (scope->findDynamic(vm.program.strings[global]))
                    return false;
            if (vm.findScriptBinding(global).env)
                return false;
        }
        const auto *entry = vm.cachedGlobal(global);
        if (!entry || entry->isAccessor() || !entry->data().is(Tag::Object))
            return false;
        const auto *fn = vm.ordinaryDataField(entry->data().object(), ops[1].a);
        return fn && reflectGet(*fn);
    }
    Value invoke(std::initializer_list<Value> args) {
        return vm.call(method, handler, {args.begin(), args.size()});
    }
};

// Inspect only current own data slots. A failed guard must not invoke
// an accessor, trap or revocation error. Callers check every target slot
// before bypassing the ordinary proxy call and its invariant checks.
Object *Machine::forwardingProxyTarget(Object *proxy, bool write, bool allowGlobal) {
    if (heap.due() || frames.size() + 1 >= stackProbeDepth ||
        protectedDepth + 1 >= int(stackProbeDepth) || (stackBudget && stackBudget->exhausted()))
        return nullptr;
    const auto &slots = payload<ProxyObject>(proxy);
    if (!slots.handler.is(Tag::Object))
        return nullptr;
    auto *handler = slots.handler.object();
    auto *target = slots.target.object();
    if (handler->flavor != Flavor::Plain || handler->primitiveWrapper || !handler->shape() ||
        (write && handler == target))
        return nullptr;
    const auto *shape = handler->shape();
    const auto matches = [write](const Shape *field) {
        return write ? field->key == "set" : field->key == "get";
    };
    const Value *method;
    if (matches(shape))
        method = &handler->elements[shape->size - 1];
    else if (shape->parent && matches(shape->parent))
        method = &handler->elements[shape->size - 2];
    else
        method = handler->readShapedField(write ? "set" : "get");
    if (!method || !method->is(Tag::Object))
        return nullptr;
    if (write ? !ProxyTrap::forwardsWrite(*this, *method)
              : !ProxyTrap::forwardsRead(*this, *method, allowGlobal))
        return nullptr;
    return target;
}

Value Machine::proxyBuiltin(Native op, Object *function, std::span<const Value> args, bool construct) {
    if (construct != (op == Native::ProxyCtor))
        error("TypeError", "invalid Proxy constructor call");
    if (op == Native::ProxyRevoke) {
        auto &target = payload<NativeObject>(function).closure;
        if (auto *proxy = static_cast<ProxyObject *>(std::exchange(target, nullptr))) {
            proxy->data.target = {};
            proxy->data.handler = {};
        }
        return {};
    }
    if (args.size() < 2 || !args[0].is(Tag::Object) || !args[1].is(Tag::Object))
        error("TypeError", "proxy target and handler must be objects");
    auto *proxy = heap.make<ProxyObject>(nullptr, ProxyState{args[0], args[1], constructible(args[0])});
    proxy->proxyCallable = args[0].object()->callable();
    if (op == Native::ProxyCtor)
        return obj(proxy);
    auto *revoke = make(Flavor::Native, functionProto);
    revoke->setFunctionIndex(int(Native::ProxyRevoke));
    payload<NativeObject>(revoke).closure = proxy;
    revoke->define("length", Value::number(0), false, false);
    revoke->define("name", text(""), false, false);
    auto *record = plain(objectProto);
    record->define("proxy", obj(proxy));
    record->define("revoke", obj(revoke));
    return obj(record);
}

Value Machine::keyValue(const std::string &key) {
    if (!key.empty() && uint8_t(key.front()) == 255)
        return symbolKeys.at(key);
    // Repeated property names also occur in set/has/descriptor traps and
    // host enumeration. Avoid filling the weak cache with sequential indices.
    if (key.size() < 32 && !key.empty() && (key.front() < '0' || key.front() > '9')) {
        if (std::ranges::all_of(key, [](unsigned char c) { return c < 128; }))
            return shortLatinString(key);
        return shortString(utf16(key));
    }
    return text(key);
}

namespace {
// Inspect the current layout *after* invoking the trap. A trap can freeze
// or redefine the property. Shaped records have data fields only, and a
// dense array without descriptors has a writable length and ordinary slots.
bool needsValueCheck(Object *target) {
    if (const auto *shape = target->shape(); shape && !target->primitiveWrapper)
        return (shape->nonConfigurable & shape->nonWritable) != 0;
    return target->flavor != Flavor::Array || target->dictionary();
}
} // namespace

Value Machine::proxyGet(Object *proxy, Value receiver, const std::string *property, int atom,
                        Value input) {
    // Computed callers supply an already coerced string or array index.
    // Defer allocating the UTF-8 spelling until a lookup really needs it.
    assert(property || input.is(Tag::String) || input.is(Tag::Number));
    // After the handler lookup, a forwarded read of an own data slot
    // satisfies the invariant even for fixed properties. A miss or a hole
    // still needs the original receiver, property key and trap invocation.
    if (auto *target = forwardingProxyTarget(proxy, false)) {
        checkAgentStop();
        if (target->flavor == Flavor::Plain && !target->primitiveWrapper && target->shape()) {
            auto *shape = target->shape();
            int slot;
            if (atom >= 0)
                slot = shapedOffset(shape, atom);
            else if (property)
                slot = shape->find(*property);
            else if (input.is(Tag::String))
                slot = computedOffset(shape, input.stringCell());
            else
                slot = shape->find(numberText(input.asNumber()));
            if (slot >= 0)
                return target->elements[slot];
        } else if (target->flavor == Flavor::Array && input.is(Tag::Number)) {
            const auto i = uint32_t(input.asNumber());
            if (i < target->elements.size() && !target->elements[i].is(Tag::Empty))
                return target->elements[i];
        }
    }
    ProxyTrap trap(*this, proxy, "get");
    if (trap.method.nullish())
        return property ? getFrom(trap.target.object(), *property, receiver)
                        : getFrom(trap.target.object(), key(input), receiver);
    std::string converted;
    if (!property) {
        converted = key(input);
        property = &converted;
    }
    const auto &key = *property;
    // Named bytecode already has a rooted literal. Computed keys may
    // supply a string directly or a canonical unsigned array index.
    Value name;
    uint32_t index = UINT32_MAX;
    if (input.is(Tag::String))
        name = input;
    else if (input.is(Tag::Number)) {
        index = uint32_t(input.asNumber());
        name = Value::stringReference(heap.makeString(std::string_view(key)));
    } else if (atom >= 0 && (key.empty() || uint8_t(key.front()) != 255))
        name = literal(atom);
    else
        name = keyValue(key);
    const ForwardedKey current{name.is(Tag::String) ? name.stringCell() : nullptr, key, atom, index};
    struct RestoreKey {
        const ForwardedKey *&slot;
        const ForwardedKey *previous;
        ~RestoreKey() { slot = previous; }
    } scope{forwardedKey, std::exchange(forwardedKey, &current)};
    Value result = trap.invoke({trap.target, name, receiver});
    if (!needsValueCheck(trap.target.object()))
        return result;
    if (auto d = ownDescriptor(trap.target.object(), key); d && !d->configurable) {
        auto skip = Value::empty();
        if (d->isAccessor() ? (d->getter().is(Tag::Undefined) && !result.is(Tag::Undefined))
                        : !compatibleDescriptor(*d, {skip, skip, result, skip, skip, skip}))
            error("TypeError", "get trap violated a fixed property");
    }
    return result;
}

void Machine::assignProxy(Object *proxy, const std::string *property, Value value, Value receiver,
                          bool strict, Value input) {
    if (!proxySet(proxy, property, value, receiver, strict && program.quickJSCompatibility, input) &&
        strict)
        error("TypeError",
              program.quickJSCompatibility ? "proxy: cannot set property" : "proxy rejected assignment");
}

bool Machine::proxySet(Object *proxy, const std::string *property, Value value, Value receiver,
                       bool throwOnReject, Value input) {
    // Like proxyGet, keep a computed string or canonical array index in
    // its original representation until the generic path needs a key.
    assert(property || input.is(Tag::String) || input.is(Tag::Number));
    // Only t[k] = v; return true, on an existing writable own slot.
    // Neither assignment nor the invariant check can invoke user code.
    if (auto *target = forwardingProxyTarget(proxy, true)) {
        checkAgentStop();
        if (target->flavor == Flavor::Plain && !target->primitiveWrapper && target->shape()) {
            auto *shape = target->shape();
            const int slot = property                ? shape->find(*property)
                             : input.is(Tag::String) ? computedOffset(shape, input.stringCell())
                                                     : shape->find(numberText(input.asNumber()));
            if (slot >= 0 && shape->writable(slot)) {
                target->elements.edit(heap.allocationBudget())[slot] = value;
                return true;
            }
        } else if (target->flavor == Flavor::Array && !target->indexedFields && !target->dictionary()) {
            uint32_t index = UINT32_MAX;
            if (input.is(Tag::Number))
                index = uint32_t(input.asNumber());
            else if (!indexOf(property ? *property : key(input), index))
                index = UINT32_MAX;
            if (index < target->elements.size() && !target->elements[index].is(Tag::Empty)) {
                target->elements.edit(heap.allocationBudget())[index] = value;
                return true;
            }
        }
    }
    ProxyTrap trap(*this, proxy, "set");
    if (trap.method.nullish())
        return property ? setFrom(trap.target.object(), *property, value, receiver, throwOnReject)
                        : setFrom(trap.target.object(), key(input), value, receiver, throwOnReject);
    std::string converted;
    if (!property) {
        converted = key(input);
        property = &converted;
    }
    const auto &key = *property;
    const auto name = input.is(Tag::String) ? input : keyValue(key);
    if (!truth(trap.invoke({trap.target, name, value, receiver})))
        return false;
    if (!needsValueCheck(trap.target.object()))
        return true;
    if (auto d = ownDescriptor(trap.target.object(), key); d && !d->configurable) {
        auto skip = Value::empty();
        if (d->isAccessor() ? d->setter().is(Tag::Undefined)
                        : !compatibleDescriptor(*d, {skip, skip, value, skip, skip, skip}))
            error("TypeError", "set trap violated a fixed property");
    }
    return true;
}

bool Machine::proxyHas(Object *proxy, const std::string &key) {
    ProxyTrap trap(*this, proxy, "has");
    auto *target = trap.target.object();
    if (trap.method.nullish())
        return has(target, key);
    if (truth(trap.invoke({trap.target, keyValue(key)})))
        return true;
    if (auto d = ownDescriptor(target, key); d && (!d->configurable || !isExtensible(target)))
        error("TypeError", "has trap hid a required property");
    return false;
}

bool Machine::proxyDelete(Object *proxy, const std::string &key) {
    ProxyTrap trap(*this, proxy, "deleteProperty");
    if (trap.method.nullish())
        return erase(trap.target, key, false);
    if (!truth(trap.invoke({trap.target, keyValue(key)})))
        return false;
    auto *target = trap.target.object();
    if (auto d = ownDescriptor(target, key); d && (!d->configurable || !isExtensible(target)))
        error("TypeError", "delete trap hid a required property");
    return true;
}

std::optional<Property> Machine::proxyOwnDescriptor(Object *proxy, const std::string &key) {
    ProxyTrap trap(*this, proxy, "getOwnPropertyDescriptor");
    auto *target = trap.target.object();
    if (trap.method.nullish())
        return ownDescriptor(target, key);
    auto result = trap.invoke({trap.target, keyValue(key)});
    if (!result.is(Tag::Object) && !result.is(Tag::Undefined))
        error("TypeError", "invalid proxy descriptor");
    auto current = ownDescriptor(target, key);
    if (result.is(Tag::Undefined)) {
        if (current && (!current->configurable || !isExtensible(target)))
            error("TypeError", "descriptor trap hid a required property");
        return {};
    }
    bool extensible = isExtensible(target);
    auto r = readDescriptor(result);
    auto boolean = [](Value v) { return Value::boolean(!v.is(Tag::Empty) && truth(v)); };
    auto value = [](Value v) { return v.is(Tag::Empty) ? Value{} : v; };
    Property d;
    d.setAccessor(!r.getter.is(Tag::Empty) || !r.setter.is(Tag::Empty));
    d.configurable = truth(r.configurable = boolean(r.configurable));
    d.enumerable = truth(r.enumerable = boolean(r.enumerable));
    if (d.isAccessor()) {
        d.getter() = r.getter = value(r.getter);
        d.setter() = r.setter = value(r.setter);
    } else {
        d.data() = r.value = value(r.value);
        d.writable = truth(r.writable = boolean(r.writable));
    }
    if ((!current && !extensible) || (current && !compatibleDescriptor(*current, r)) ||
        (!d.configurable &&
         (!current || current->configurable || (!d.isAccessor() && !d.writable && current->writable))))
        error("TypeError", "descriptor trap violated the target descriptor");
    return d;
}

bool Machine::proxyDefine(Object *proxy, const std::string &key, PropertyRequest r, bool throwOnReject) {
    ProxyTrap trap(*this, proxy, "defineProperty");
    auto *target = trap.target.object();
    if (trap.method.nullish())
        return applyDescriptor(target, key, r, throwOnReject);
    auto *desc = plain(objectProto);
    auto add = [&](const char *name, Value v, bool flag = false) {
        if (!v.is(Tag::Empty))
            desc->define(name, flag ? Value::boolean(truth(v)) : v);
    };
    add("value", r.value);
    add("writable", r.writable, true);
    add("get", r.getter);
    add("set", r.setter);
    add("enumerable", r.enumerable, true);
    add("configurable", r.configurable, true);
    if (!truth(trap.invoke({trap.target, keyValue(key), obj(desc)})))
        return false;
    auto current = ownDescriptor(target, key);
    // In the compatibility dialect this operation uses the immediate target's
    // own flag, even when an inner Proxy would intercept isExtensible.
    const bool extensible = program.quickJSCompatibility ? target->extensible : isExtensible(target);
    bool fixed = !r.configurable.is(Tag::Empty) && !truth(r.configurable);
    if (!current ? (!extensible || fixed)
                 : (!compatibleDescriptor(*current, r) || (fixed && current->configurable) ||
                    (!current->configurable && !current->isAccessor() && current->writable &&
                     !r.writable.is(Tag::Empty) && !truth(r.writable))))
        error("TypeError", "defineProperty trap violated the target descriptor");
    return true;
}

std::vector<std::string> Machine::proxyKeys(Object *proxy) {
    ProxyTrap trap(*this, proxy, "ownKeys");
    auto *target = trap.target.object();
    if (trap.method.nullish())
        return keys(target, false, true);
    auto list = trap.invoke({trap.target});
    if (!list.is(Tag::Object))
        error("TypeError", "ownKeys must return an object");
    auto length = std::min(9007199254740991., std::max(0., std::trunc(number(get(list, "length")))));
    std::unordered_set<std::string> unique;
    std::vector<std::string> result;
    for (uint64_t i = 0; i < length; ++i) {
        auto item = get(list, std::to_string(i));
        if (!item.is(Tag::String) && !item.is(Tag::Symbol))
            error("TypeError", "invalid ownKeys element");
        auto key = propertyKey(item);
        if (!unique.insert(key).second)
            error("TypeError", "duplicate key in ownKeys");
        result.push_back(std::move(key));
    }
    bool extensible = isExtensible(target);
    if (program.quickJSCompatibility && !payload<ProxyObject>(proxy).handler.is(Tag::Object))
        error("TypeError", "revoked proxy");
    auto names = keys(target, false, true);
    for (auto &key : names) {
        auto d = ownDescriptor(target, key);
        if ((!extensible || (d && !d->configurable)) && !unique.contains(key))
            error("TypeError", "ownKeys omitted a required key");
    }
    if (!extensible && names.size() != result.size())
        error("TypeError", "ownKeys reported extra keys");
    return result;
}

Object *Machine::getPrototype(Object *o) {
    if (o->flavor != Flavor::Proxy)
        return o->prototype;
    ProxyTrap trap(*this, o, "getPrototypeOf");
    auto *target = trap.target.object();
    if (trap.method.nullish())
        return getPrototype(target);
    auto v = trap.invoke({trap.target});
    if (!v.is(Tag::Object) && !v.is(Tag::Null))
        error("TypeError", "invalid proxy prototype");
    auto *proto = v.is(Tag::Object) ? v.object() : nullptr;
    if (!isExtensible(target) && getPrototype(target) != proto)
        error("TypeError", "getPrototypeOf trap violated the target prototype");
    return proto;
}

bool Machine::setPrototype(Object *o, Object *proto) {
    if (o->flavor == Flavor::Proxy) {
        ProxyTrap trap(*this, o, "setPrototypeOf");
        auto *target = trap.target.object();
        if (trap.method.nullish())
            return setPrototype(target, proto);
        if (!truth(trap.invoke({trap.target, proto ? obj(proto) : Value::null()})))
            return false;
        if (!isExtensible(target) && getPrototype(target) != proto)
            error("TypeError", "setPrototypeOf trap violated the target prototype");
        return true;
    }
    if (o->prototype == proto)
        return true;
    if (!o->extensible || o->immutablePrototype)
        return false;
    for (auto *p = proto; p && p->flavor != Flavor::Proxy; p = p->prototype)
        if (p == o)
            return false;
    o->prototype = proto;
    return true;
}

bool Machine::isExtensible(Object *o) {
    if (o->flavor != Flavor::Proxy)
        return o->extensible;
    ProxyTrap trap(*this, o, "isExtensible");
    auto *target = trap.target.object();
    if (trap.method.nullish())
        return isExtensible(target);
    bool result = truth(trap.invoke({trap.target}));
    if (result != isExtensible(target))
        error("TypeError", "isExtensible trap disagreed with target");
    return result;
}

bool Machine::preventExtensions(Object *o) {
    if (o->flavor != Flavor::Proxy) {
        if (auto *view = payloadIf<ViewObject>(o)) {
            const auto &buffer = payload<BufferObject>(view->buffer);
            if (view->tracksLength || (buffer.growable && !buffer.shared()))
                return false;
        }
        o->extensible = false;
        return true;
    }
    ProxyTrap trap(*this, o, "preventExtensions");
    auto *target = trap.target.object();
    if (trap.method.nullish())
        return preventExtensions(target);
    bool result = truth(trap.invoke({trap.target}));
    if (result && isExtensible(target))
        error("TypeError", "preventExtensions trap left target extensible");
    return result;
}

bool Machine::isArray(Value v) {
    while (v.is(Tag::Object) && v.object()->flavor == Flavor::Proxy) {
        v = payload<ProxyObject>(v.object()).target;
        if (!v.is(Tag::Object))
            error("TypeError", "revoked proxy");
    }
    return v.is(Tag::Object) && v.object()->flavor == Flavor::Array;
}

Value Machine::proxyCall(Object *o, Value self, std::span<const Value> args, Object *newTarget) {
    if (newTarget && !payload<ProxyObject>(o).constructible)
        error("TypeError", "proxy is not a constructor");
    ProxyTrap trap(*this, o, newTarget ? "construct" : "apply");
    if (trap.method.nullish())
        return newTarget ? constructWithTarget(trap.target, newTarget, args)
                         : call(trap.target, self, args);
    if (!newTarget)
        return trap.invoke({trap.target, self, array(args)});
    auto result = trap.invoke({trap.target, array(args), obj(newTarget)});
    if (!result.is(Tag::Object))
        error("TypeError", "construct trap must return an object");
    return result;
}
} // namespace rockjs
