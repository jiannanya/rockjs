#include "rockjs/engine.hpp"
#include "frontend/diagnostics.hpp"
#include "frontend/lexer.hpp"
#include "vm/machine.hpp"
#include "vm/modules.hpp"
#include <algorithm>
#include <chrono>
#include <functional>

namespace rockjs {

Machine::ScriptBinding Machine::findScriptBinding(int name) const {
    for (auto *env = globalEnv; env; env = env->parent) {
        const auto &layout = program.layouts[env->layout];
        std::span<const int> searchOrder;
        if (layout.needsLexicalSearchOrder()) {
            const auto &order = program.functions[layout.owner].script->lexicalSearchOrder;
            searchOrder = {order.get(), layout.lexicalDeclarations.size()};
        }
        if (const int slot = layout.findLexical(name, searchOrder); slot >= 0)
            return {env, slot};
    }
    return {};
}

std::optional<Value> Machine::readRuntimeBinding(Env *env, int name) {
    for (auto *scope = env; scope; scope = scope->parent)
        if (auto *value = scope->findDynamic(program.strings[name]))
            return *value;
    if (auto binding = findScriptBinding(name); binding.env) {
        auto value = binding.env->slots[binding.slot];
        if (value.is(Tag::Empty))
            bindingError(BindingFailure::Uninitialized, name);
        return value;
    }
    return std::nullopt;
}

bool Machine::writeRuntimeBinding(Env *env, int name, Value value) {
    for (auto *scope = env; scope; scope = scope->parent) {
        if (auto *target = scope->findDynamic(program.strings[name])) {
            *target = value;
            return true;
        }
    }
    if (auto binding = findScriptBinding(name); binding.env) {
        auto &target = binding.env->slots[binding.slot];
        if (target.is(Tag::Empty))
            bindingError(BindingFailure::Uninitialized, name);
        if (program.layouts[binding.env->layout].isConstant(binding.slot))
            bindingError(BindingFailure::ReadOnly, name);
        target = value;
        return true;
    }
    return false;
}

Env *Machine::instantiateScript(int id) {
    const auto &code = program.functions[id];
    const auto &layout = program.layouts[code.layout];
    const auto &declarations = *code.script;
    auto ownGlobal = [&](int name) -> const Property * {
        const auto &properties = global->properties().fields;
        auto it = properties.find(program.strings[name]);
        return it == properties.end() ? nullptr : &it->second;
    };
    auto checkLexicalConflict = [&](int name) {
        if (findScriptBinding(name).env)
            bindingError(BindingFailure::Redeclaration, name);
    };
    for (int slot : layout.lexicalDeclarations) {
        int name = layout.nameAt(slot);
        checkLexicalConflict(name);
        if (auto *existing = ownGlobal(name); existing && !existing->configurable)
            bindingError(BindingFailure::RestrictedGlobal, name);
    }
    for (auto function : declarations.functions)
        checkLexicalConflict(function.name);
    for (int name : declarations.variables)
        checkLexicalConflict(name);
    if (program.quickJSCompatibility)
        for (const auto &legacy : declarations.legacy)
            checkLexicalConflict(legacy.name);
    for (auto it = declarations.functions.rbegin(); it != declarations.functions.rend(); ++it) {
        auto *existing = ownGlobal(it->name);
        bool allowed = existing ? existing->configurable ||
                                     (!existing->isAccessor() && existing->writable && existing->enumerable)
                                : global->extensible;
        if (!allowed)
            bindingError(BindingFailure::GlobalFunction, it->name);
    }
    if (!global->extensible)
        for (int name : declarations.variables)
            if (!ownGlobal(name))
                bindingError(BindingFailure::GlobalVariable, name);

    auto *env = heap.makeEnvironment(globalEnv, code.layout, layout.bindingCount());
    env->varScope = env->globalScope = true;
    env->slots[code.thisSlot] = obj(global);
    auto defineVariable = [&](int name) {
        if (!ownGlobal(name))
            global->define(program.strings[name], {}, true, true, false);
    };
    for (auto legacy : declarations.legacy) {
        bool allowed = !findScriptBinding(legacy.name).env && (global->extensible || ownGlobal(legacy.name));
        env->slots[legacy.slot] = Value::boolean(allowed);
        if (allowed && legacy.define)
            defineVariable(legacy.name);
    }
    // Only published lexical bindings and deferred global functions need a
    // persistent script scope. Other activations are rooted by their frames
    // and by any closures the script creates.
    if (!globalEnv || !layout.lexicalDeclarations.empty() || !declarations.functions.empty())
        globalEnv = env;
    if (!declarations.functions.empty()) {
        scriptClosures.reserve(scriptClosures.size() + declarations.functions.size());
        for (auto function : declarations.functions) {
            const auto &name = program.strings[function.name];
            auto position = Value::constant(double(scriptClosures.size()));
            scriptClosures.push_back({env, function.code});
            global->define(name, position, true, true, false);
            global->dictionary()->fields.at(name).family = IntrinsicFamily::ScriptClosure;
            globalCache[function.name] = nullptr;
        }
        // A lookup site that cached a descriptor must resolve its deferred value
        // after a subsequent script replaces the declaration.
        ++global->dictionary()->revision;
    }
    for (int name : declarations.variables)
        defineVariable(name);
    return env;
}
void Machine::materializeScriptFunction(Property &slot) {
    // The global environment chain keeps scopes with deferred declarations alive.
    const auto pending = scriptClosures[size_t(slot.data().asNumber())];
    slot.data() = closure(pending.code, pending.environment);
    slot.family = IntrinsicFamily::Ready;
}

int Machine::compileScriptEvaluation(std::string_view input, std::string_view filename, bool async, bool strict,
                                     bool backtraceBarrier) {
    ScriptEvaluation *cached = nullptr;
    if (input.size() <= 4096 && filename.size() <= 1024) {
        const auto hash = std::hash<std::string_view>{}(input) * 131 + std::hash<std::string_view>{}(filename);
        cached = &scriptEvaluations[hash];
        if (cached->code >= 0 && cached->async == async && cached->strict == strict &&
            cached->barrier == backtraceBarrier && cached->filename == filename && cached->source == input)
            return cached->code;
    }
    int code;
    const auto templates = program.templates.size();
    try {
        code = appendScript(program, input, filename, true, async, strict);
    } catch (const SyntaxError &failure) {
        if (program.quickJSCompatibility)
            syntaxError(failure, filename);
        error("SyntaxError", failure.what());
    } catch (const MemoryLimitExceeded &) {
        throw;
    } catch (const Error &failure) {
        error("SyntaxError", failure.what());
    }
    program.functions[code].backtraceBarrier = backtraceBarrier;
    synchronizeProgramCaches();
    if (cached && templates == program.templates.size())
        *cached = {std::string(input), std::string(filename), code, async, strict, backtraceBarrier};
    return code;
}
Value Machine::evaluateScript(Value source, bool async, std::string_view filename, bool backtraceBarrier,
                              bool forceStrict) {
    checkNativeStack();
    if (source.is(Tag::String))
        if (const auto ascii = source.stringCell()->asciiView())
            return evaluateScriptSource(*ascii, async, filename, backtraceBarrier, forceStrict);
    return evaluateScriptSource(utf8(toString(source)), async, filename, backtraceBarrier, forceStrict);
}
Value Machine::evaluateScriptSource(std::string_view source, bool async, std::string_view filename,
                                    bool backtraceBarrier, bool forceStrict) {
    return evaluateScriptSource(source, async, filename, backtraceBarrier, forceStrict, nullptr);
}
Value Machine::evaluateScriptSource(std::string_view source, bool async, std::string_view filename,
                                    bool backtraceBarrier, bool forceStrict, const Value *receiver) {
    const auto code = compileScriptEvaluation(source, filename, async, forceStrict, backtraceBarrier);
    Value self = receiver ? *receiver : obj(global);
    if (receiver && !program.functions[code].strict && !self.is(Tag::Object))
        self = self.nullish() ? obj(global) : obj(toObject(self));
    auto *env = instantiateScript(code);
    if (receiver)
        env->slots[program.functions[code].thisSlot] = self;
    hasDynamicGlobals = true;
    if (async)
        return startResumable(closure(code, env).object(), env, self, true);
    return execute(code, env);
}

void Machine::evaluateInteractive(std::string_view source, Output diagnostics, bool forceStrict,
                                  bool hexadecimal, bool timing) {
    using Clock = std::chrono::steady_clock;
    auto start = timing ? Clock::now() : Clock::time_point{};
    struct RestoreRoots {
        std::vector<Value> &values;
        size_t previousSize;
        ~RestoreRoots() { values.resize(previousSize); }
    } roots{pins, pins.size()};
    try {
        standardLibrary = true;
        installHostGlobals();
        auto evaluation = evaluateScript(text(source), true, "<evalScript>", true, forceStrict);
        pins.push_back(evaluation);
        auto &promise = *static_cast<PromiseObject *>(evaluation.object());
        promise.handled = true;
        if (promise.rejectionId)
            pendingRejections.erase(promise.rejectionId);
        drainPromiseJobs();
        if (promise.state == PromiseObject::State::Rejected)
            diagnostics(inspect(promise.result, hexadecimal) + '\n');
        else if (promise.state == PromiseObject::State::Pending)
            output("Promise { <pending> }\n");
        else {
            auto result = get(promise.result, "value");
            output(inspect(result, hexadecimal) + '\n');
            set(obj(global), "_", result, false);
        }
        reportRejections();
    } catch (const Signal &signal) {
        pins.push_back(signal.value);
        diagnostics(inspect(signal.value, hexadecimal) + '\n');
    } catch (const MemoryLimitExceeded &) {
        throw;
    } catch (const Error &diagnostic) {
        diagnostics(std::string(diagnostic.what()) + '\n');
    }
    if (timing) {
        auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start);
        output(numberText(elapsed.count()) + " ms\n");
    }
}


std::vector<std::string> Machine::completeInteractive(std::string_view path, std::string_view prefix) {
    standardLibrary = true;
    installHostGlobals();
    auto addBindingNames = [&](auto &&add) {
        for (auto *env = globalEnv; env; env = env->parent) {
            const auto &layout = program.layouts[env->layout];
            for (int slot : layout.lexicalDeclarations)
                add(program.strings[layout.nameAt(slot)]);
            if (env->dynamic)
                for (const auto &[name, value] : *env->dynamic)
                    add(name);
        }
    };
    auto ordinary = [](Object *object) {
        return object->flavor != Flavor::Proxy && object->flavor != Flavor::ModuleNamespace;
    };
    // Completion may inspect data descriptors. Stop at any accessor or exotic
    // lookup that could run user code merely because the user pressed Tab.
    auto member = [&](Object *object, const std::string &name) {
        for (; object && ordinary(object); object = object->prototype) {
            if (object->shape())
                if (const auto *slot = object->readShapedField(name))
                    return *slot;
            if (auto *property = object->findProperty(name))
                return property->value();
        }
        return Value::empty();
    };
    auto binding = [&](const std::string &name) {
        for (auto *env = globalEnv; env; env = env->parent) {
            if (auto *value = env->findDynamic(name))
                return *value;
            const auto &layout = program.layouts[env->layout];
            for (int slot : layout.lexicalDeclarations)
                if (program.strings[layout.nameAt(slot)] == name)
                    return env->slots[slot];
        }
        return member(global, name);
    };

    Object *object = global;
    std::vector<std::string> matches;
    auto add = [&](const std::string &name) {
        if (name.empty() || !name.starts_with(prefix) || uint8_t(name.front()) == 255)
            return;
        try {
            Lexer lexer(name, "<completion>");
            auto token = lexer.next(nullptr, nullptr);
            if (token.kind == TokenKind::Word && !token.escaped && token.begin == 0 && token.end == name.size())
                matches.push_back(name);
        } catch (const MemoryLimitExceeded &) {
            throw;
        } catch (const Error &) {
            // A string property need not be a valid identifier.
        }
    };
    if (path.empty())
        addBindingNames(add);
    else {
        const auto first = path.find('.');
        auto value = binding(std::string(path.substr(0, first)));
        auto separator = first;
        while (separator != std::string_view::npos && value.is(Tag::Object)) {
            path.remove_prefix(separator + 1);
            separator = path.find('.');
            if (path.empty() || separator == 0)
                return {};
            value = member(value.object(), std::string(path.substr(0, separator)));
        }
        if (!value.is(Tag::Object))
            return {};
        object = value.object();
    }
    for (; object; object = object->prototype) {
        if (object->flavor == Flavor::Proxy)
            break;
        if (object->flavor == Flavor::ModuleNamespace) {
            if (auto *exports = static_cast<ModuleNamespace *>(object)->linkedExports())
                for (const auto &[name, binding] : *exports)
                    add(name);
            break;
        }
        if (object->shape()) {
            for (auto *shape = object->shape(); shape->parent; shape = shape->parent)
                add(shape->key);
        } else {
            for (const auto *node : object->properties().order)
                add(node->first);
        }
        if (object->flavor == Flavor::Array || object->stringBox())
            add("length");
    }
    std::sort(matches.begin(), matches.end());
    matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
    return matches;
}

} // namespace rockjs
