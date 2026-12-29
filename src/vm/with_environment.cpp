#include "compiler/arguments.hpp"
#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include "vm/modules.hpp"

namespace rockjs {
using BindingKind = BindingReference::Kind;

Value Machine::readGlobalProperty(int nameId, bool required) {
    const auto *property = cachedGlobal(nameId);
    if (property && !property->isAccessor())
        return property->data();
    const auto &name = program.strings[nameId];
    if (property || has(global, name))
        return get(obj(global), name);
    if (required)
        bindingError(BindingFailure::Missing, nameId);
    return {};
}

void Machine::writeGlobalProperty(int nameId, Value value, bool strict) {
    auto *property = cachedGlobal(nameId);
    if (property && property->writable && !property->isAccessor()) {
        property->data() = value;
        return;
    }
    const auto &name = program.strings[nameId];
    if (strict && !property && !has(global, name))
        bindingError(BindingFailure::Missing, nameId);
    set(obj(global), name, value, strict);
}

Value Machine::readGlobalName(Env *env, int name) {
    if (hasDynamicGlobals)
        if (auto value = readRuntimeBinding(env, name))
            return *value;
    return readGlobalProperty(name, true);
}

void Machine::writeGlobalName(Env *env, int name, Value value, bool strict) {
    if (hasDynamicGlobals && writeRuntimeBinding(env, name, value))
        return;
    writeGlobalProperty(name, value, strict);
}

Value Machine::resolveGlobalReference(Env *env, int nameId) {
    // The compiler has handled lexical names and object environments. Only
    // runtime bindings can take priority over the global object here.
    if (hasDynamicGlobals) {
        const auto &name = program.strings[nameId];
        for (auto *scope = env; scope; scope = scope->parent)
            if (scope->findDynamic(name))
                return obj(heap.make<ReferenceObject>(
                    nullptr, BindingReference{BindingKind::Eval, scope, nullptr, nameId, -1}));
        if (auto binding = findScriptBinding(nameId); binding.env)
            return obj(heap.make<ReferenceObject>(
                nullptr, BindingReference{BindingKind::Local, binding.env, nullptr, nameId, binding.slot}));
    }
    return Value::boolean(cachedGlobal(nameId) || has(global, program.strings[nameId]));
}

Value Machine::readAssignmentReference(Value reference, int nameId, bool strict) {
    if (!reference.is(Tag::Boolean))
        return readBinding(payload<ReferenceObject>(reference.object()), strict);
    if (!reference.asBoolean())
        bindingError(BindingFailure::Missing, nameId);
    return readGlobalProperty(nameId, strict);
}

void Machine::writeAssignmentReference(Value reference, int nameId, Value value, bool strict) {
    if (!reference.is(Tag::Boolean)) {
        writeBinding(payload<ReferenceObject>(reference.object()), value, strict);
        return;
    }
    if (strict && !reference.asBoolean())
        bindingError(BindingFailure::Missing, nameId);
    writeGlobalProperty(nameId, value, strict);
}

Value Machine::resolveBinding(Env *env, int nameId, bool withWrite, bool strict) {
    const auto &name = program.strings[nameId];
    auto reference = [&](BindingKind kind, Env *scope, Object *base, int slot = -1) {
        return obj(
            heap.make<ReferenceObject>(nullptr, BindingReference{kind, scope, base, nameId, slot}));
    };
    bool crossedEval = false;
    for (; env; env = env->parent) {
        if (program.layouts[env->layout].kind == Layout::Kind::With) {
            auto *base = static_cast<ObjectEnv *>(env)->object;
            if (has(base, name)) {
                auto unscopables = get(obj(base), propertyKey(unscopablesSymbol));
                if (!unscopables.is(Tag::Object) || !truth(get(unscopables, name)))
                    return reference(BindingKind::With, nullptr, base);
            }
            continue;
        }
        const auto &layout = program.layouts[env->layout];
        if (const int slot = layout.find(nameId); slot >= 0) {
            if (program.quickJSCompatibility && name == "arguments") {
                if (crossedEval && layout.kind == Layout::Kind::ImplicitArguments && env->findDynamic(name))
                    return reference(BindingKind::Eval, env, nullptr);
                if (!crossedEval && layout.kind == Layout::Kind::FormalArguments) {
                    const auto &owner = program.functions[layout.owner];
                    return reference(BindingKind::Local, owner.layout == env->layout ? env : env->parent,
                                     nullptr, owner.argumentsSlot);
                }
            }
            int module = layout.module;
            if (module >= 0 && modules->imported(module, slot))
                return reference(BindingKind::Import, env, nullptr, slot);
            // A property in an intervening object environment takes priority.
            // Do not reject an outer constant until that lookup has finished.
            if (withWrite && layout.isConstant(slot) && (strict || slot != layout.functionName))
                bindingError(BindingFailure::ReadOnly, nameId);
            if (crossedEval && layout.owner >= 0) {
                const auto &owner = program.functions[layout.owner];
                if (owner.layout == env->layout)
                    return reference(BindingKind::Local, env, nullptr, arguments::firstFormal(layout, owner, slot));
            }
            return reference(BindingKind::Local, env, nullptr, slot);
        }
        // A with scope or nested direct eval can force a normally static
        // function-name reference onto this path. Match the compiler's
        // binding unless lookup originated in a separate eval source.
        if (program.quickJSCompatibility && !crossedEval && layout.owner >= 0) {
            const auto &owner = program.functions[layout.owner];
            crossedEval = owner.evalCode;
            if (owner.nameLayout >= 0 && program.layouts[owner.nameLayout].find(nameId) >= 0)
                continue;
        }
        if (env->findDynamic(name))
            return reference(BindingKind::Eval, env, nullptr);
    }
    if (hasDynamicGlobals)
        if (auto binding = findScriptBinding(nameId); binding.env)
            return reference(BindingKind::Local, binding.env, nullptr, binding.slot);
    return reference(has(global, name) ? BindingKind::Global : BindingKind::Unresolved, nullptr, global);
}

Value Machine::readBinding(const BindingReference &ref, bool strict, bool allowUnresolved) {
    const auto &name = program.strings[ref.name];
    switch (ref.kind) {
    case BindingKind::Local: {
        auto value = ref.env->slots[ref.slot];
        if (value.is(Tag::Empty))
            bindingError(BindingFailure::Uninitialized, ref.name);
        return value;
    }
    case BindingKind::Import:
        return modules->read(*this, *modules->imported(program.layouts[ref.env->layout].module, ref.slot));
    case BindingKind::Eval: {
        auto *v = ref.env->findDynamic(name);
        return v ? *v : Value{};
    }
    case BindingKind::Unresolved:
        if (!allowUnresolved)
            bindingError(BindingFailure::Missing, ref.name);
        return {};
    default:
        if (has(ref.base, name))
            return get(obj(ref.base), name);
        if (strict)
            error("ReferenceError", name + " is no longer defined");
        return {};
    }
}

void Machine::writeBinding(const BindingReference &ref, Value value, bool strict) {
    const auto &name = program.strings[ref.name];
    switch (ref.kind) {
    case BindingKind::Local: {
        auto &slot = ref.env->slots[ref.slot];
        auto &layout = program.layouts[ref.env->layout];
        if (slot.is(Tag::Empty))
            uninitializedWrite(layout, ref.slot);
        if (layout.isConstant(ref.slot)) {
            if (strict || ref.slot != layout.functionName)
                bindingError(BindingFailure::ReadOnly, ref.name);
        } else
            slot = value;
        break;
    }
    case BindingKind::Import:
        error("TypeError", "assignment to import");
    case BindingKind::Eval:
        ref.env->dynamicBinding(name) = value;
        break;
    default:
        if (ref.kind == BindingKind::With) {
            if (!has(ref.base, name) && strict)
                bindingError(BindingFailure::Missing, ref.name);
        } else if (strict && (ref.kind == BindingKind::Unresolved || !has(ref.base, name)))
            bindingError(BindingFailure::Missing, ref.name);
        if (!setFrom(ref.base, name, value, obj(ref.base)) && strict)
            error("TypeError", "cannot set property " + name);
    }
}

bool Machine::deleteBinding(const BindingReference &ref) {
    if (ref.kind == BindingKind::Local || ref.kind == BindingKind::Import)
        return false;
    const auto &name = program.strings[ref.name];
    if (ref.kind == BindingKind::Eval) {
        if (ref.env->dynamic)
            ref.env->dynamic->erase(name);
        return true;
    }
    return ref.kind == BindingKind::Unresolved || erase(obj(ref.base), name, false);
}
} // namespace rockjs
