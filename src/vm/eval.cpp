#include "compiler/arguments.hpp"
#include "frontend/diagnostics.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <functional>

namespace rockjs {
namespace {
std::vector<int> outerLayouts(Env *env) {
    std::vector<int> layouts;
    for (; env; env = env->parent)
        layouts.push_back(env->layout);
    std::reverse(layouts.begin(), layouts.end());
    return layouts;
}

// A complete signed decimal integer needs no scope, bytecode or cache entry.
template <class Unit> std::optional<double> decimalIntegerExpression(std::basic_string_view<Unit> source) {
    const bool negative = source.starts_with('-');
    if (negative || source.starts_with('+'))
        source.remove_prefix(1);
    // Fifteen decimal digits convert exactly to binary64. Leading zeroes
    // may select legacy syntax and need the regular compiler's checks.
    if (source.empty() || source.size() > 15 || (source.size() != 1 && source.front() == '0'))
        return std::nullopt;
    uint64_t integer = 0;
    for (const auto ch : source) {
        const auto digit = unsigned(ch - '0');
        if (digit > 9)
            return std::nullopt;
        integer = integer * 10 + digit;
    }
    return negative ? -double(integer) : double(integer);
}
} // namespace

Env *Machine::variableEnvironment(Env *lexical, int functionName) const {
    while (lexical && !lexical->varScope) {
        // Simple catch parameters can receive eval function declarations
        // in QuickJS. Ordinary var declarations still target the caller.
        if (functionName >= 0 && program.quickJSCompatibility && lexical->layout >= 0) {
            const auto &layout = program.layouts[lexical->layout];
            if (layout.kind == Layout::Kind::SimpleCatch && layout.find(functionName) >= 0)
                return lexical;
        }
        lexical = lexical->parent;
    }
    return lexical;
}
int Machine::evalDeclarationSlot(Env *target, int nameId) const {
    const auto &layout = program.layouts[target->layout];
    // Eval can introduce a deletable var that hides only the implicit
    // arguments object. An explicit var or formal has an ordinary slot.
    if (layout.kind == Layout::Kind::ImplicitArguments && program.strings[nameId] == "arguments")
        return -1;
    const int slot = layout.find(nameId);
    if (program.quickJSCompatibility && layout.owner >= 0) {
        const auto &owner = program.functions[layout.owner];
        if (owner.layout == target->layout)
            return arguments::firstFormal(layout, owner, slot);
    }
    return slot;
}
void Machine::declareEvalBinding(Env *lexical, int nameId, bool function) {
    const auto &name = program.strings[nameId];
    auto *target = variableEnvironment(lexical, function ? nameId : -1);
    if (target && !target->globalScope) {
        if (evalDeclarationSlot(target, nameId) < 0) {
            auto &binding = target->dynamicBinding(name);
            if (program.quickJSCompatibility)
                binding = {};
            hasDynamicGlobals = true;
        }
    } else if (!function && !global->findProperty(name))
        global->define(name, {});
}
void Machine::initializeEvalFunction(Env *lexical, int nameId, Value function, bool laterVar) {
    const auto &name = program.strings[nameId];
    auto *target = variableEnvironment(lexical, nameId);
    if (target && !target->globalScope) {
        const int slot = evalDeclarationSlot(target, nameId);
        if (slot >= 0)
            target->slots[slot] = function;
        else
            target->dynamicBinding(name) = laterVar ? Value{} : function;
        return;
    }
    auto *property = global->findProperty(name);
    if (!property || property->configurable)
        global->define(name, function);
    else
        property->data() = function;
}

Value Machine::evaluate(Value source, Env *parent, bool strict, int origin) {
    if (!source.is(Tag::String))
        return source;
    const auto ascii = source.stringCell()->asciiView();
    std::optional<double> number;
    if (ascii)
        number = decimalIntegerExpression(*ascii);
    else if (const auto wide = source.stringCell()->flatWide())
        number = decimalIntegerExpression(*wide);
    if (number) {
        checkNativeStack();
        return Value::constant(*number);
    }
    const int code = ascii ? compileEvaluation(*ascii, parent, strict, origin)
                           : compileEvaluation(utf8(source.string()), parent, strict, origin);
    return executeEvaluation(code, parent);
}

bool Machine::EvaluationEntry::matchesScope(const Env *env) const {
    for (auto it = layouts.rbegin(); it != layouts.rend(); ++it) {
        if (!env || env->layout != *it)
            return false;
        env = env->parent;
    }
    return !env;
}

int Machine::compileEvaluation(std::string_view input, Env *parent, bool strict, int origin) {
    checkNativeStack();
    int id;
    try {
        EvaluationEntry *cached = nullptr;
        if (origin != dynamicFunctionOrigin && input.size() <= 4096) {
            auto hash = std::hash<std::string_view>{}(input) ^ (std::hash<int>{}(origin) << 1) ^ size_t(strict);
            for (auto *env = parent; env; env = env->parent)
                hash = hash * 131 + unsigned(env->layout);
            cached = &evaluations[hash];
            if (cached->code >= 0 && cached->origin == origin && cached->strict == strict &&
                cached->source == input && cached->matchesScope(parent)) {
                cached->reused = true;
                return cached->code;
            }
        }
        auto outer = outerLayouts(parent);
        const auto templates = program.templates.size();
        const DynamicCodePool::Start start(program);
        id = compileEval(program, input, outer, strict, origin);
        heap.chargeStorage(start.storageSince(program, id, input.size()));
        id = agent.dynamicCode.publish(program, start, id);
        // Tagged templates use the identity of the parse instance.
        if (cached && templates == program.templates.size())
            *cached = {std::string(input), std::move(outer), id, origin, strict};
    } catch (const SyntaxError &err) {
        syntaxError(err);
    } catch (const MemoryLimitExceeded &) {
        throw;
    } catch (const Error &err) {
        error("SyntaxError", err.what());
    }
    synchronizeProgramCaches();
    return id;
}

Value Machine::executeEvaluation(int id, Env *parent) {
    DynamicCodePin pin(program.functions[id]);
    const auto &code = program.functions[id];
    auto *variable = variableEnvironment(parent);
    // Validate every declaration before making any changes to the variable environment.
    for (const auto &ins : code.instructions) {
        const bool annex = ins.op == Op::DeclareAnnexVar && program.quickJSCompatibility;
        if (ins.op != Op::DeclareEval && !annex)
            continue;
        const auto &name = program.strings[ins.a];
        for (auto *e = parent; e; e = e->parent) {
            if (e->layout >= 0) {
                const auto &layout = program.layouts[e->layout];
                if (layout.findLexical(ins.a) >= 0)
                    bindingError(BindingFailure::EvalConflict, ins.a);
            }
            if (e == variable)
                break;
        }
        if (!variable || variable->globalScope) {
            if (findScriptBinding(ins.a).env)
                bindingError(BindingFailure::EvalConflict, ins.a);
            if (annex)
                continue;
            auto property = ownDescriptor(global, name);
            const bool allowed = !property ? global->extensible
                                 : !ins.b || property->configurable ||
                                                       (!property->isAccessor() && property->writable && property->enumerable);
            if (!allowed)
                bindingError(BindingFailure::GlobalEval, ins.a);
        }
    }
    const auto count = program.layouts[code.layout].bindingCount();
    Env *env;
    if (code.escapes)
        env = heap.makeEnvironment(parent, code.layout, count);
    else {
        env = reuseEnvironment(parent, code.layout, count);
        std::ranges::fill(env->slots, Value::empty());
    }
    env->varScope = code.strict;
    for (int slot : code.varSlots)
        env->slots[slot] = {};
    return execute(id, env);
}

Value Machine::createDynamicFunction(Native kind, std::span<const Value> args, Object *newTarget) {
    std::string parameters;
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (i)
            parameters += ',';
        parameters += key(args[i]);
    }
    auto body = args.empty() ? std::string{} : key(args.back());
    auto *environment = globalEnv;
    DynamicFunctionEntry *cached = nullptr;
    int id = -1;
    if (parameters.size() <= 4096 && body.size() <= 4096 - parameters.size()) {
        // Parameter and body syntax are independently validated. Compare the
        // original inputs, which retain the boundary between them.
        const auto hash = std::hash<std::string_view>{}(parameters) * 131 +
                          std::hash<std::string_view>{}(body) + size_t(kind);
        cached = &dynamicFunctions[hash];
        if (cached->code >= 0 && cached->kind == kind && cached->globalScope == environment &&
            cached->parameters == parameters && cached->body == body) {
            cached->reused = true;
            id = cached->code;
        }
    }
    if (id < 0) {
        auto form = [kind](std::string_view params, std::string_view statements,
                           DynamicFunctionBoundaries *boundaries = nullptr) {
            std::string source;
            source.reserve(params.size() + statements.size() + 45);
            source += kind == Native::AsyncFunctionCtor || kind == Native::AsyncGeneratorFunctionCtor
                          ? "(async function" : "(function";
            if (kind == Native::GeneratorFunctionCtor || kind == Native::AsyncGeneratorFunctionCtor)
                source += '*';
            source += " anonymous(";
            source += params;
            if (boundaries)
                boundaries->parametersClose = source.size() + 1;
            source += "\n) {\n";
            source += statements;
            if (boundaries)
                boundaries->bodyClose = source.size() + 1;
            source += "\n})";
            return source;
        };
        const ParseOptions grammar{.quickJSCompatibility = program.quickJSCompatibility};
        auto validate = [&](std::string_view source) {
            try {
                auto tree = parse(source, "<Function>", grammar);
                if (tree->children.size() != 1 || tree->children[0]->kind != Kind::Expr ||
                    tree->children[0]->children[0]->kind != Kind::Function)
                    error("SyntaxError", "invalid function source");
            } catch (const SyntaxError &e) {
                if (program.quickJSCompatibility)
                    syntaxError(e);
                error("SyntaxError", e.what());
            } catch (const MemoryLimitExceeded &) {
                throw;
            } catch (const Error &e) {
                error("SyntaxError", e.what());
            }
        };
        DynamicFunctionBoundaries boundaries;
        auto source = form(parameters, body, &boundaries);
        std::optional<SyntaxTree> parsed;
        try {
            parsed.emplace(parseDynamicFunction(source, "<Function>", boundaries, grammar));
        } catch (const MemoryLimitExceeded &) {
            throw;
        } catch (const Error &failure) {
            // Diagnostics retain the independent source positions of both grammar inputs.
            validate(form(parameters, ""));
            validate(form("", body));
            error("SyntaxError", failure.what());
        }
        const auto templates = program.templates.size();
        checkNativeStack();
        try {
            const DynamicCodePool::Start start(program);
            id = compileDynamicFunction(program, source, **parsed, outerLayouts(environment));
            heap.chargeStorage(start.storageSince(program, id, source.size()));
            id = agent.dynamicCode.publish(program, start, id);
        } catch (const SyntaxError &failure) {
            syntaxError(failure);
        } catch (const MemoryLimitExceeded &) {
            throw;
        } catch (const Error &failure) {
            error("SyntaxError", failure.what());
        }
        synchronizeProgramCaches();
        if (cached && templates == program.templates.size())
            *cached = {std::move(parameters), std::move(body), environment, kind, id};
    }
    checkNativeStack();
    DynamicCodePin pin(program.functions[id]);
    auto *prototype = newTarget ? prototypeFromConstructor(newTarget, kind) : nullptr;
    Value function = closure(id, environment);
    if (prototype)
        function.object()->prototype = prototype;
    return function;
}
} // namespace rockjs
