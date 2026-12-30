#include "vm/machine.hpp"
#include "vm/protected_call.hpp"
#include "vm/agent.hpp"
#include "vm/dispatch.hpp"
#include "runtime/host_timers.hpp"
#include "runtime/host_io.hpp"
#include "runtime/host_signals.hpp"
#include "runtime/host_workers.hpp"
#include "runtime/host_callable.hpp"
#include "vm/test_agents.hpp"
#include "vm/modules.hpp"
#include "rockjs/engine.hpp"
#include "compiler/numeric_leaf.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "runtime/calendar.hpp"
#include "runtime/collection.hpp"
#include "runtime/object_payload.hpp"
#include <algorithm>
#include <cmath>
#include <ostream>
#include <unordered_set>
namespace rockjs {
Machine::Machine(Agent &execution, Program &p, Output out, std::span<const std::string> args, bool standard,
                 bool testHost)
    : agent(execution), stackBudget(agent.stackBudget.bytes() ? &agent.stackBudget : nullptr),
      stackProbeDepth(agent.stackBudget.probeDepth()),
      hasMultipleRealms(agent.hasMultipleRealms),
      program(p), realmIdentity(agent.allocateRealmIdentity()), standardLibrary(standard),
      stopAgent(agent.testWorker ? &agent.testAgents->stopFlag()
                                : agent.workerStop ? agent.workerStop : agent.interruptFlag),
      emptyShape(agent.emptyShape), keptObjects(agent.keptObjects), registeredSymbols(agent.registeredSymbols),
      heap(agent.heap), symbolKeys(agent.symbolKeys), symbolCount(agent.symbolCount), promiseJobs(agent.promiseJobs),
      pendingRejections(agent.pendingRejections), nextRejection(agent.nextRejection),
      protectedDepth(agent.protectedDepth), atomicWaiters(agent.atomicWaiters), output(out) {
    if (!agent.root)
        agent.root = this;
    if (stopAgent) {
        regexScratch.interruptOwner = this;
        regexScratch.interruptCheck = [](void *owner) { static_cast<Machine *>(owner)->checkAgentStop(); };
    }
    realmRecord = heap.make<RealmRecord>(*this, heap);
    synchronizeProgramCaches();
    initialize(args, testHost);
}
Machine::~Machine() = default;
[[noreturn]] void Machine::interruptAgent() const {
    if (agent.interruptFlag && stopAgent == agent.interruptFlag)
        throw HostInterrupt();
    throw Error("agent has been stopped");
}
bool Machine::checkStackLimits(std::optional<Signal> *escape) {
    if (stackBudget) {
        if (frames.size() <= 1 && !protectedDepth && agent.activeRealms.empty()) {
            // Specialized and general entry points use different native frames.
            stackBudget->rebase();
        } else if (stackBudget->exhausted())
            return stackOverflow(escape);
    }
    const auto depth = std::max(frames.size(), size_t(protectedDepth));
    return depth < stackProbeDepth || checkDeepStack(depth, escape);
}
bool Machine::checkDeepStack(size_t depth, std::optional<Signal> *escape) {
    const auto headroom = agent.stackBudget.threadHeadroom();
    if (depth > 1024 || headroom == StackBudget::Headroom::Exhausted ||
        (headroom == StackBudget::Headroom::Unknown && depth > 256))
        return stackOverflow(escape);
    return true;
}
bool Machine::stackOverflow(std::optional<Signal> *escape) {
    if (!escape)
        error("InternalError", "stack overflow");
    *escape = Signal{makeError("InternalError", "stack overflow"), currentLine()};
    return false;
}
void Machine::synchronizeProgramCaches() {
    lastErrorStack.depth = 0;
    synchronizeAtomCaches();
}
void Machine::compileScriptBody(Object *function) {
    compileDeferredFunction(program, function->functionIndex());
    synchronizeAtomCaches();
}
const Code *Machine::specializableBody(Value value) {
    if (!value.is(Tag::Object) || value.object()->flavor != Flavor::Function ||
        !usesCurrentRealm(value.object()) || hasNativeStackLimit() || frames.size() >= stackProbeDepth ||
        protectedDepth >= int(stackProbeDepth))
        return nullptr;
    // The first call may be inside a loop or sort. Compile its validated
    // body before inspecting the plan, without executing any user code.
    auto &code = scriptBody(value.object());
    if (code.deferred != Code::Deferred::None)
        compileScriptBody(value.object());
    return &code;
}
const Code *Machine::arrayCallbackBody(Value callback) {
    if (!hasNativeStackLimit())
        return specializableBody(callback);
    // With an embedding stack budget, only inspect an already compiled
    // function. Callers must prove that evaluation cannot invoke script.
    if (!callback.is(Tag::Object) || callback.object()->flavor != Flavor::Function ||
        !usesCurrentRealm(callback.object()) || frames.size() >= stackProbeDepth ||
        protectedDepth >= int(stackProbeDepth))
        return nullptr;
    const auto &body = scriptBody(callback.object());
    if (body.deferred != Code::Deferred::None)
        return nullptr;
    checkNativeStack();
    return &body;
}
void Machine::synchronizeAtomCaches() {
    literals.resize(program.strings.size(), Value::empty());
    globalCache.resize(program.strings.size());
}
Value Machine::initializeLiteral(size_t index) {
    return programText(program.strings[index]);
}
Value Machine::programText(std::string_view bytes, std::string *scratch) {
    if (bytes.size() < 48 || bytes.size() > String::maxLength)
        return text(bytes);
    if (!std::all_of(bytes.begin(), bytes.end(), [](unsigned char byte) { return byte < 128; }))
        return string(utf16(bytes));
    // Atoms and uncompressed sources have stable addresses in Program.
    // Decompressed slices must take ownership of their temporary buffer.
    if (scratch && !scratch->empty()) {
        assert(bytes.data() == scratch->data() && bytes.size() == scratch->size());
        return latin1String(std::move(*scratch));
    }
    return Value::stringReference(heap.makeString(String::ProgramAscii{bytes}));
}
void Machine::discardRegExpExec(Value receiver, std::span<const Value> args) {
    ProtectedCall guard(protectedDepth);
    executeRegExp(receiver, args.empty() ? Value{} : args.front(), false);
}
bool Machine::canSkipDiscardedMethod(Env *env, Location receiver, int key) {
    auto *base = loopBinding(env, receiver);
    if (!base || !base->is(Tag::Object) || frames.size() > 256 || protectedDepth > 256 || hasNativeStackLimit())
        return false;
    const auto *callee = ordinaryDataField(base->object(), key);
    return callee && callee->is(Tag::Object) && callee->object()->flavor == Flavor::Native &&
           canDiscardNativeResult(Native(callee->object()->functionIndex()));
}
void Machine::traceRoots(Marker &m) {
    for (auto &layout : literalShapes) {
        layout.checkedPrototype = nullptr;
        m.mark(layout.constants);
    }
    ++collectionEpoch;
    lastTypedCopy = {};
    typedEdits = {};
    typedSearch = {};
    // Inactive register windows reuse their storage. Discard weak, stale
    // scratch values before their referents can be reclaimed.
    for (size_t i = frames.size(); i < frameStorage.size(); ++i)
        frameStorage[i].stack.clear();
    namedCache.clear();
    computedFields.clear();
    instanceChecks.clear();
    parsedStrings.clear();
    lastFormattedDate.string = nullptr;
    lastHostAscii = nullptr;
    lastErrorStack.text = {};
    lastErrorStack.depth = 0;
    utcDateStrings.clear();
    concatenations.clear();
    functionSources.clear();
    // Each realm owns independent source caches but all realms of the
    // agent share the same program and dynamically compiled units.
    if (!agent.dynamicCode.empty()) {
        // Keep hot entries between collections. A single use does not
        // justify retaining an entire parse unit in an otherwise cold slot.
        // Active calls and live function objects are marked independently.
        auto retain = [&](auto &cache) {
            for (auto &entry : cache.entries()) {
                if (entry.code < 0)
                    continue;
                auto &body = program.functions[entry.code];
                if (!body.recyclable)
                    continue;
                if (entry.reused)
                    body.referenced = true;
                else
                    entry = {};
            }
        };
        retain(evaluations);
        retain(dynamicFunctions);
    }
    bigintWidths.clear();
    legacyEscapes.clear();
    jsonPrimitiveArray.reset();
    jsonArrayCache = {};
    if (modules)
        modules->trace(m);
    // Explicit memory pressure is a good time to release conversion
    // caches. Ordinary collections keep frequently reused number strings.
    if (heap.collectionRequested()) {
        std::vector<Value>().swap(smallNumberStrings);
        std::vector<String *>().swap(shortStrings);
        shortStringCount = 0;
    } else {
        for (auto v : smallNumberStrings)
            m.mark(v);
    }
    m.mark(generatorProto);
    m.mark(asyncGeneratorProto);
    m.mark(generatorFnProto);
    m.mark(asyncFnProto);
    m.mark(asyncGeneratorFnProto);
    m.mark(asyncIteratorSymbol);
    m.mark(globalEnv);
    for (Value name : typeNames)
        m.mark(name);
    m.mark(functionTypeName);
    m.mark(throwTypeError);
    m.mark(promiseConstructor);
    m.mark(promisePrototype);
    m.mark(baseErrorConstructor);
    m.mark(disposableStackPrototype);
    m.mark(asyncDisposableStackPrototype);
    for (auto *prototype : errorPrototypes)
        m.mark(prototype);
    for (auto *root : {global, objectProto, arrayProto, functionProto, stringProto, numberProto,
                       booleanProto})
        m.mark(root);
    for (auto v : characterStrings)
        m.mark(v);
    for (auto v : literals)
        m.mark(v);
    // Large entries stay cached while at least one array still borrows their elements.
    for (auto *values : constantElements)
        if (values && values->values.size() <= retainedLiteralElements)
            m.mark(values);
    if (shapeKeys)
        for (const auto &entry : *shapeKeys)
            m.mark(entry.values);
    for (auto v : templateObjects)
        m.mark(v);
    for (auto *frame : frames) {
        m.mark(frame->env);
        m.mark(frame->reusableBlock);
        m.mark(frame->function);
        m.mark(frame->receiver);
        m.mark(frame->completion);
        for (auto &h : frame->handlers) {
            m.mark(h.env);
            m.mark(h.saved.dest);
            m.mark(h.saved.result);
            m.mark(h.prior);
        }
        for (auto v : frame->stackRoots())
            m.mark(v);
        for (auto v : frame->callRoots)
            m.mark(v);
    }
    for (auto *frame = nativeFrame; frame; frame = frame->caller)
        m.mark(frame->function);
    m.mark(arrayValuesFunction);
    m.mark(arrayToString);
    m.mark(intrinsicFunctionConstructor);
    m.mark(iteratorSymbol);
    m.mark(disposeSymbol);
    m.mark(asyncDisposeSymbol);
    m.mark(hasInstanceSymbol);
    m.mark(speciesSymbol);
    m.mark(spreadableSymbol);
    m.mark(unscopablesSymbol);
    m.mark(tagSymbol);
    m.mark(arrayConstructor);
    m.mark(toPrimitiveSymbol);
    m.mark(regexpProto);
    m.mark(regexpConstructor);
    if (legacyRegExp) {
        m.mark(legacyRegExp->subject);
        m.mark(legacyRegExp->input);
    }
    m.mark(matchSymbol);
    m.mark(searchSymbol);
    m.mark(replaceSymbol);
    m.mark(splitSymbol);
    m.mark(matchAllSymbol);
    m.mark(regexpIteratorProto);
    m.mark(shadowRealmPrototype);
    m.mark(dateProto);
    m.mark(bigProto);
    m.mark(symbolProto);
    for (auto &[id, v] : bigConstants)
        m.mark(v);
    m.mark(bufferProto);
    m.mark(sharedBufferProto);
    m.mark(dataViewProto);
    m.mark(typedArrayConstructor);
    for (auto *p : typedConstructors)
        m.mark(p);
    for (auto *p : typedProtos)
        m.mark(p);
    for (auto *p : collectionProtos)
        m.mark(p);
    m.mark(iteratorProto);
    for (auto *proto : extraIteratorProtos)
        m.mark(proto);
    m.mark(iteratorBase);
    m.mark(iteratorCtor);
    m.mark(iteratorHelperProto);
    m.mark(iteratorWrapperProto);
    m.mark(weakRefProto);
    m.mark(finalizationProto);
    m.mark(filePrototype);
    m.mark(workerPrototype);
    m.mark(workerConstructor);
    for (auto v : pins)
        m.mark(v);
}
void Machine::discardWeakCaches() {
    typedConversion.discardDead();
    for (auto *&values : constantElements)
        if (values && !values->marked)
            values = nullptr;
    if (regexSubject.source && !regexSubject.source->isMarked())
        regexSubject = {};
    // Keep live labels across ordinary collections. When a stream of
    // distinct strings saturates the cache, discard it in one pass.
    const bool reused = std::exchange(reusedShortString, false);
    if (!shortStringCount) {
        // No entries were added since a previous sweep emptied the
        // cache. Stop paying to scan and retain it on an idle heap.
        std::vector<String *>().swap(shortStrings);
    } else if (!reused && shortStringCount * 4 >= maxShortStrings * 3) {
        std::ranges::fill(shortStrings, nullptr);
        shortStringCount = 0;
    } else {
        for (auto &entry : shortStrings)
            if (entry && !entry->isMarked()) {
                entry = nullptr;
                --shortStringCount;
            }
    }
    for (auto &e : transientEnvs)
        e.env.marked = false;
}
void Machine::collect() {
    Marker m(symbolKeys);
    m.mark(agent.root->realmRecord);
    for (auto *active : agent.activeRealms)
        m.mark(active->realmRecord);
    for (const auto &[id, reason] : pendingRejections)
        m.mark(reason);
    for (const auto &waiter : atomicWaiters)
        m.mark(waiter.promise);
    if (agent.hostTimers)
        agent.hostTimers->trace(m);
    if (agent.hostIo)
        agent.hostIo->trace(m);
    if (agent.hostSignals)
        agent.hostSignals->trace(m);
    if (agent.hostWorkers)
        agent.hostWorkers->trace(m);
    for (const auto &job : promiseJobs)
        job.trace(m);
    for (auto &[key, value] : registeredSymbols)
        m.mark(value);
    for (auto *target : keptObjects)
        m.mark(target);
    if (agent.hostRootCache)
        agent.hostRootCache->discardIdleRoots();
    for (auto *root = agent.hostValues; root; root = root->next)
        m.mark(root->value);
    m.drain();
    m.finishWeak();
    if (!m.registries().empty())
        queueFinalizations(m.registries());
    agent.root->discardWeakCaches();
    std::erase_if(agent.realms, [](const auto &realm) {
        if (!realm->realmRecord->marked)
            return true;
        realm->discardWeakCaches();
        return false;
    });
    std::erase_if(symbolKeys, [](const auto &item) { return !item.second.cell()->marked; });
    agent.dynamicCode.sweep(program);
    heap.sweep();
}
void Machine::error(std::string_view name, std::string_view message, const ErrorLocation *location) {
    throw Signal{makeError(name, message, location), currentLine()};
}
Value Machine::makeError(std::string_view name, std::string_view message, const ErrorLocation *location) {
    static constexpr std::array names{"Error", "TypeError", "RangeError", "EvalError",
                                      "URIError", "ReferenceError", "SyntaxError"};
    auto found = std::find(names.begin(), names.end(), name);
    Native intrinsic = found == names.end() ? Native::Error : found == names.end() - 1 ? Native::SyntaxError
                                                        : Native(int(Native::Error) + (found - names.begin()));
    if (name == "InternalError")
        intrinsic = Native::InternalError;
    Object *proto = intrinsicPrototype(intrinsic);
    auto *e = makeErrorObject(proto);
    if (intrinsic == Native::Error && name != "Error")
        e->define("name", text(name), false);
    auto units = utf16(message);
    auto diagnostic = units.size() <= 128 ? shortString(units) : string(std::move(units));
    e->define("message", diagnostic, false);
    if (location && program.quickJSCompatibility) {
        if (location->stackFirst)
            captureErrorStack(e, false, location);
        e->define("fileName", text(location->source), false);
        e->define("lineNumber", Value::number(location->line), false);
        e->define("columnNumber", Value::number(location->column), false);
        if (!location->stackFirst)
            captureErrorStack(e, false, location);
    } else
        captureErrorStack(e, false, location);
    return obj(e);
}
Value Machine::typeError(std::string_view message, std::optional<Signal> *escape) {
    if (!escape)
        error("TypeError", message);
    *escape = Signal{makeError("TypeError", message), currentLine()};
    return {};
}
Value Machine::call(Value f, Value self, std::span<const Value> args, bool construct, std::optional<Signal> *escape) {
    if (f.is(Tag::Object) && f.object()->flavor == Flavor::Native)
        return callOne(f, self, args, construct, nullptr, nullptr, escape);
    if (!construct && f.is(Tag::Object) && f.object()->flavor == Flavor::Function &&
        usesCurrentRealm(f.object())) {
        const auto &code = scriptBody(f.object());
        if (code.window || code.stackFrame) {
            if (auto value = tryFieldMethod(code, self, args))
                return *value;
        } else if (code.reader) {
            if (auto value = tryFieldReader(code, self, args))
                return *value;
        }
    }
    std::vector<Value> storage;
    while (true) {
        if (f.is(Tag::Object) && payloadIf<BoundObject>(f.object())) {
            std::vector<const BoundCall *> chain;
            size_t count = args.size();
            while (f.is(Tag::Object) && payloadIf<BoundObject>(f.object())) {
                auto *bound = payloadIf<BoundObject>(f.object());
                chain.push_back(bound);
                count += bound->arguments.size();
                f = bound->target;
                if (!construct)
                    self = bound->receiver;
            }
            std::vector<Value> merged;
            merged.reserve(count);
            for (auto i = chain.rbegin(); i != chain.rend(); ++i)
                merged.insert(merged.end(), (*i)->arguments.begin(), (*i)->arguments.end());
            merged.insert(merged.end(), args.begin(), args.end());
            storage = std::move(merged);
            args = storage;
        }
        auto v = callOne(f, self, args, construct, nullptr, nullptr, escape);
        if (!tail.pending)
            return v;
        tail.pending = false;
        f = tail.fn;
        self = tail.self;
        storage.swap(tail.args);
        tail.args.clear();
        args = storage;
        construct = false;
    }
}
bool Machine::updateCaptured(Object *fn, const Code &c, Value &result) {
    if (c.updatesCapture()) {
        const auto &update = c.callPlan->update;
        auto *scope = functionEnvironment(fn);
        for (int depth = update.binding.depth; depth; --depth)
            scope = scope->parent;
        auto &slot = scope->slots[update.binding.slot];
        if (slot.is(Tag::Number) && !program.layouts[scope->layout].isConstant(update.binding.slot)) {
            Value previous = slot;
            slot = stepNumber(slot, update.decrement ? -1 : 1);
            result = update.returnsValue ? (update.postfix ? previous : slot) : Value{};
            return true;
        }
    }
    return false;
}
[[noreturn]] void Machine::rejectConstructor(Object *fn) {
    if (fn->flavor == Flavor::Function) {
        const auto &name = program.functionName(scriptBody(fn));
        if (!name.empty())
            error("TypeError", name + " is not a constructor");
    }
    error("TypeError", "value is not a constructor");
}
void Machine::releaseCopiedArguments(size_t level, std::span<const Value> actual) {
    if (!level || actual.empty() || protectedDepth)
        return;
    auto &caller = *frames[level - 1];
    // A fused call keeps its evaluated inputs in a separate, borrowed array.
    if (caller.fixedStackSize == SIZE_MAX && caller.callRoots.size() == actual.size() + 2 &&
        caller.callRoots.data() + 2 == actual.data()) {
        caller.callRoots = caller.callRoots.first(2);
        return;
    }
    // Only retire an entire consumed suffix of the caller's operand stack.
    // Arguments from apply, spread arrays, native frames or a tail-call buffer
    // have different storage and must never be modified here.
    auto count = caller.stack.size();
    if (caller.operandTop)
        count = size_t(*caller.operandTop - caller.stack.data());
    else if (caller.windowCallSlots)
        count = caller.windowCallSlots;
    else if (caller.fixedStackSize != SIZE_MAX)
        return;
    if (actual.size() <= count && caller.stack.data() + count - actual.size() == actual.data())
        std::fill_n(caller.stack.data() + count - actual.size(), actual.size(), Value{});
}
Value Machine::callOne(Value f, Value self, std::span<const Value> args, bool construct,
                       Object *newTarget, Machine *constructionCaller, std::optional<Signal> *escape) {
    if (!f.is(Tag::Object) || !f.object()->callable())
        return typeError(program.quickJSCompatibility ? "not a function" : "value is not callable", escape);
    if (!checkNativeStack(escape)) [[unlikely]]
        return {};
    auto *fn = f.object();
    if (hasMultipleRealms) [[unlikely]] {
        if (construct && !constructible(f))
            rejectConstructor(fn);
        if (auto *realm = functionRealm(fn); realm && realm != this)
            return callInRealm(*realm, f, self, args, construct, newTarget);
    }
    if (fn->flavor == Flavor::Proxy)
        return proxyCall(fn, self, args, construct ? (newTarget ? newTarget : fn) : nullptr);
    if (fn->flavor == Flavor::Native) {
#if ROCKJS_SPLIT_DISPATCH
        // Script-to-script calls never need the native builtins' temporaries.
        return [&]() -> Value {
#endif
        const auto &native = payload<NativeObject>(fn);
        const int nativeIndex = native.code;
        if (construct && nativeIndex == int(Native::Date) && (!newTarget || newTarget == fn) && args.size() == 1 &&
            args.front().is(Tag::Number))
            return constructNumericDate(args.front().asNumber());
        if (!construct) {
            if (nativeIndex == int(Native::ReflectGet) && args.size() >= 2 && args[0].is(Tag::Object)) {
                if (auto field = readForwardedField(args[0].object(), args[1]); !field.is(Tag::Empty))
                    return field;
            }
            if (hasPrimitiveTypedCall(Native(nativeIndex)))
                if (auto result = primitiveTypedCall(Native(nativeIndex), self, args); !result.is(Tag::Empty))
                    return result;
            if (nativeIndex == int(Native::CollectionGet) || nativeIndex == int(Native::CollectionHas)) {
                // Reading a collection neither coerces keys nor invokes JavaScript.
                const auto *data = self.is(Tag::Object) ? payloadIf<CollectionObject>(self.object()) : nullptr;
                if (data && data->brand() == fn->collectionBrand)
                    return data->lookup(args.empty() ? Value{} : args.front(), nativeIndex == int(Native::CollectionHas));
            }
            if (nativeIndex == int(Native::Push))
                if (auto value = appendDenseArray(self, args))
                    return *value;
            if (nativeIndex == int(Native::Pop) && self.is(Tag::Object)) {
                auto *array = self.object();
                if (array->flavor == Flavor::Array && array->length &&
                    array->length == array->elements.size() && !array->elements.back().is(Tag::Empty) &&
                    !array->properties().fields.contains("length")) {
                    auto value = array->elements.back();
                    array->elements.pop_back(heap.allocationBudget());
                    --array->length;
                    return value;
                }
            }
            if (nativeIndex == int(Native::DateNow))
                return Value::constant(currentTimeMilliseconds());
            if (nativeIndex == int(Native::CharCode) && self.is(Tag::String)) {
                const auto index = args.empty() ? Value{} : args.front();
                if (index.is(Tag::Number))
                    return stringCharCode(self.stringCell(), index.asNumber());
                if (index.is(Tag::Undefined))
                    return stringCharCode(self.stringCell(), 0);
            }
            if ((nativeIndex == int(Native::PadStart) || nativeIndex == int(Native::PadEnd)) &&
                self.is(Tag::String) && !args.empty() && args[0].is(Tag::Number)) {
                const auto requested = args[0].asNumber();
                const auto filler = args.size() > 1 ? args[1] : Value{};
                if (requested <= stackPaddingUnits && (filler.is(Tag::String) || filler.is(Tag::Undefined)))
                    return padString(self, requested, filler, nativeIndex == int(Native::PadStart));
            }
            if (nativeIndex == int(Native::Create) && !args.empty() &&
                (args.size() < 2 || args[1].is(Tag::Undefined))) {
                auto prototype = args.front();
                if (prototype.is(Tag::Object) || prototype.is(Tag::Null))
                    return obj(plain(prototype.is(Tag::Object) ? prototype.object() : nullptr));
            }
            if (nativeIndex == int(Native::Is))
                return Value::boolean(sameValue(args.empty() ? Value{} : args[0],
                                                args.size() < 2 ? Value{} : args[1]));
            if (!args.empty() && (nativeIndex == int(Native::Number) || nativeIndex == int(Native::String))) {
                auto first = args[0];
                if (nativeIndex == int(Native::Number)) {
                    if (first.is(Tag::Number))
                        return first;
                    if (first.is(Tag::Boolean))
                        return Value::number(first.asBoolean());
                } else if (first.is(Tag::Number) || first.is(Tag::String))
                    return stringValue(first);
            }
            if ((nativeIndex >= int(Native::Abs) && nativeIndex <= int(Native::Max)) ||
                nativeIndex == int(Native::MathIMul))
                if (auto value = fastNumericMath(Native(nativeIndex), args))
                    return *value;
            if (nativeIndex == int(Native::CollectionPut) && self.is(Tag::Object)) {
                auto *data = payloadIf<CollectionObject>(self.object());
                const auto key = args.empty() ? Value{} : args.front();
                if (data && data->brand() == fn->collectionBrand && (!data->weak || Collection::weakKey(key))) {
                    data->put(key, args.size() < 2 ? Value{} : args[1]);
                    return self;
                }
            }
        }
        auto *closure = native.closure;
        NativeFrame frame{nativeFrame, fn, frames.size()};
        nativeFrame = &frame;
        struct RestoreFrame {
            NativeFrame *&active;
            NativeFrame *previous;
            ~RestoreFrame() { active = previous; }
        } restore{nativeFrame, frame.caller};
        ProtectedCall guard(protectedDepth);
        if (nativeIndex == int(Native::RegExec) && !construct)
            return executeRegExp(self, args.empty() ? Value{} : args.front(), true);
        if (nativeIndex == int(Native::HostCallback)) [[unlikely]] {
            if (construct)
                rejectConstructor(fn);
            return static_cast<HostCallable *>(closure)->invoke(*this, self, args);
        }
        if (nativeIndex == int(Native::HostConstructor)) [[unlikely]] {
            if (!construct)
                error("TypeError", "host constructor requires new");
            const auto result = static_cast<HostCallable *>(closure)->invoke(*this, obj(newTarget ? newTarget : fn), args);
            if (!result.is(Tag::Object))
                error("TypeError", "host constructor must return an object");
            return result;
        }
        if (nativeIndex == int(Native::ArrayFromAsyncFulfilled) || nativeIndex == int(Native::ArrayFromAsyncRejected)) {
            resumeArrayFromAsync(closure, args.empty() ? Value{} : args.front(),
                                 nativeIndex == int(Native::ArrayFromAsyncRejected));
            return {};
        }
        if (nativeIndex >= int(Native::ShadowRealmCtor) && nativeIndex <= int(Native::ShadowRealmImportReject)) {
            if (construct && nativeIndex != int(Native::ShadowRealmCtor))
                rejectConstructor(fn);
            return shadowRealmBuiltin(Native(nativeIndex), self, args,
                                      construct ? (newTarget ? newTarget : fn) : nullptr, closure);
        }
        if (nativeIndex >= int(Native::ProxyCtor) && nativeIndex <= int(Native::ProxyRevoke))
            return proxyBuiltin(Native(nativeIndex), fn, args, construct);
        auto *environment = static_cast<Env *>(closure);
        if (newTarget && nativeIndex >= int(Native::Number) && nativeIndex <= int(Native::Boolean))
            return primitiveConstructor(Native(nativeIndex), args, construct, newTarget);
        if (newTarget && nativeIndex == int(Native::WeakRefCtor))
            return weakRefConstructor(args.empty() ? Value{} : args.front(), construct, newTarget);
        if (construct && nativeIndex == int(Native::FinalizationCtor))
            return finalizationBuiltin(Native::FinalizationCtor, self, args, newTarget ? newTarget : fn);
        if (nativeIndex >= int(Native::GeneratorNext) &&
            nativeIndex <= int(Native::AsyncIteratorReject)) {
            if (construct)
                error("TypeError", "function is not a constructor");
            return generatorBuiltin(Native(nativeIndex), self, args, environment);
        }
        if (nativeIndex >= int(Native::IteratorCtor) && nativeIndex <= int(Native::IteratorDispose))
            return iteratorBuiltin(Native(nativeIndex), self, args, construct ? (newTarget ? newTarget : fn) : nullptr);
        if (newTarget && nativeIndex >= int(Native::I8Ctor) && nativeIndex <= int(Native::BigU64Ctor))
            return typedBuiltin(Native(nativeIndex), self, args, construct, newTarget);
        if (newTarget && nativeIndex == int(Native::RegExp))
            return regexBuiltin(Native::RegExp, self, args, construct, newTarget);
        if (newTarget && nativeIndex == int(Native::Date))
            return dateBuiltin(Native::Date, self, args, construct, newTarget);
        if (newTarget && isDynamicFunctionConstructor(Native(nativeIndex)))
            return createDynamicFunction(Native(nativeIndex), args, newTarget);
        if (newTarget && nativeIndex == int(Native::DataViewCtor))
            return dataViewBuiltin(Native::DataViewCtor, self, args, construct, newTarget);
        if (newTarget && nativeIndex >= int(Native::MapCtor) && nativeIndex <= int(Native::WeakSetCtor))
            return collectionBuiltin(Native(nativeIndex), self, args, construct, newTarget);
        if (newTarget &&
            (nativeIndex == int(Native::BufferCtor) || nativeIndex == int(Native::SharedBufferCtor)))
            return bufferBuiltin(Native(nativeIndex), self, args, construct, newTarget);
        if (nativeIndex >= int(Native::WorkerCtor) && nativeIndex <= int(Native::WorkerSetMessage)) [[unlikely]]
            return hostWorkerBuiltin(Native(nativeIndex), self, args, construct ? (newTarget ? newTarget : fn) : nullptr);
        if (nativeIndex >= int(Native::PromiseCtor) &&
            nativeIndex <= int(Native::PromiseSettledReject))
            return promiseBuiltin(Native(nativeIndex), self, args, construct, environment, newTarget);
        if (nativeIndex == int(Native::ModuleImported))
            return modules->nameSpace(*this, int(environment->slots[0].asNumber()));
        if (nativeIndex == int(Native::ModuleDeferredDependency)) {
            auto &slots = environment->slots;
            auto remaining = slots[1].asNumber() - 1;
            slots[1] = Value::constant(remaining);
            if (remaining == 0)
                completeDeferredImport(int(slots[0].asNumber()), slots[2]);
            return {};
        }
        if (nativeIndex == int(Native::ModuleFulfilled) || nativeIndex == int(Native::ModuleRejected)) {
            int module = int(environment->slots[0].asNumber());
            modules->completeAsync(*this, module, args.empty() ? Value{} : args.front(),
                                   nativeIndex == int(Native::ModuleRejected));
            return {};
        }
        if (fn->collectionBrand >= 0) {
            const auto *data =
                self.is(Tag::Object) ? payloadIf<CollectionObject>(self.object()) : nullptr;
            if (construct || !data || data->brand() != fn->collectionBrand)
                error("TypeError", "invalid collection receiver");
            return collectionBuiltin(Native(nativeIndex), self, args, false);
        }
        if (nativeIndex >= int(Native::SuppressedError) && nativeIndex <= int(Native::DisposalSyncFallback))
            return disposalBuiltin(Native(nativeIndex), self, args, construct ? (newTarget ? newTarget : fn) : nullptr,
                                   environment);
        return invokeNative(Native(nativeIndex), self, args, construct, escape);
#if ROCKJS_SPLIT_DISPATCH
        }();
#endif
    }
    auto &c = scriptBody(fn);
    if (c.returnsSelf && !construct) {
        checkAgentStop();
        return f;
    }
    if (c.needsLowering) {
        if (c.deferred != Code::Deferred::None)
            compileScriptBody(fn);
        // A verified numeric return can leave the generic body packed until a call needs it.
        if (!construct && c.hasNumericLeaf())
            if (auto result = runNumericLeaf(c, args))
                return Value::number(*result, heap);
        prepareExecution(c, program);
    }
    const bool derived = c.functionKind == FunctionKind::DerivedConstructor ||
                         c.functionKind == FunctionKind::DefaultDerived;
    if (!construct && (derived || c.functionKind == FunctionKind::BaseConstructor))
        error("TypeError", program.quickJSCompatibility ? "class constructors must be invoked with 'new'"
                                                       : "class constructor requires new");
    if (construct && c.functionKind == FunctionKind::DefaultDerived) {
        ProtectedCall guard(protectedDepth);
        Value instance = constructParent(f, newTarget ? newTarget : fn, args);
        initializeClass(f, instance, false);
        return instance;
    }
    if (c.stackFrame && !construct)
        return runStackFrame(fn, self, args, escape);
    if (c.window && !construct)
        return runWindow(fn, self, args, escape);
    Value captured;
    if (!construct && updateCaptured(fn, c, captured))
        return captured;
    if (!construct && c.hasNumericLeaf())
        if (auto result = runNumericLeaf(c, args))
            return Value::number(*result, heap);
    if (construct) {
        if (!payload<FunctionObject>(fn).constructible)
            rejectConstructor(fn);
        auto *entry = payload<FunctionObject>(fn).prototype;
        if (derived)
            self = Value::empty();
        else {
            auto &caller = constructionCaller ? *constructionCaller : *this;
            auto *prototype = newTarget && newTarget != fn
                                  ? caller.prototypeFromConstructor(newTarget, Native::Object)
                                  : entry && !entry->isAccessor() && entry->data().is(Tag::Object)
                                        ? entry->data().object()
                                        : caller.prototypeFromConstructor(fn, Native::Object);
            self = obj(plain(prototype));
            if (c.functionKind == FunctionKind::BaseConstructor) {
                ProtectedCall guard(protectedDepth);
                initializeClass(f, self, false);
            }
        }
    } else if (!c.strict && !self.is(Tag::Object))
        self = self.nullish() ? obj(global) : obj(toObject(self));
    if (c.writer || (c.reader && !construct))
        if (auto v = runObjectLeaf(c, self, args, construct))
            return *v;
    // A chain of strict tail calls can run indefinitely. Reenter the normal
    // dispatch loop at a due GC safepoint, with live arguments in a rooted frame.
    if (c.leaf && c.leaf->failedCalls < 8 &&
        (!c.leaf->terminalCall || (!construct && (!heap.due() || protectedDepth)))) {
        if (auto v = runLeafCode(*c.leaf, fn, self, args))
            return construct && !v->is(Tag::Object) ? self : *v;
        if (c.leaf->methodCalls)
            ++c.leaf->failedCalls;
    }
    if (c.forwardsMethod() && self.is(Tag::Object) && args.size() <= maxApplyArguments) {
        auto method = forwardedTarget(c, self.object());
        if (method.is(Tag::Object)) {
            // Match the protection of the native apply call while borrowing the caller's span.
            ProtectedCall guard(protectedDepth);
            std::optional<Value> direct;
            if (method.object()->flavor == Flavor::Function && usesCurrentRealm(method.object()) && protectedDepth <= 256) {
                const auto &target = scriptBody(method.object());
                if (target.writer || target.reader)
                    direct = runObjectLeaf(target, self, args, false);
            }
            Value result = direct ? *direct : call(method, self, args);
            if (construct && (!c.returnsForwardedResult || !result.is(Tag::Object)))
                return self;
            return c.returnsForwardedResult ? result : Value{};
        }
    }
    int entry = 0;
    if (!construct && c.entryBranches)
        if (auto result = runEntryBranches(*c.entryBranches, self, args, entry); !result.is(Tag::Empty))
            return result;
    size_t size = program.layouts[c.layout].bindingCount();
    auto *environment = functionEnvironment(fn);
    Env *env;
    if (c.escapes)
        env = heap.makeEnvironment(environment, c.layout, size);
    else {
        env = reuseEnvironment(environment, c.layout, size);
        for (int slot : c.lexicalSlots)
            env->slots[slot] = Value::empty();
    }
    env->varScope = true;
    for (int slot : c.varSlots)
        env->slots[slot] = {};
    for (size_t i = 0; i < c.parameterSlots.size(); ++i)
        env->slots[c.parameterSlots[i]] = i < args.size() ? args[i] : Value{};
    if (c.restSlot >= 0)
        env->slots[c.restSlot] = array(args.subspan(std::min(args.size(), c.parameterSlots.size())));
    if (c.thisSlot >= 0)
        env->slots[c.thisSlot] = self;
    if (c.homeSlot >= 0)
        env->slots[c.homeSlot] = obj(payload<FunctionObject>(fn).classState->home);
    if (c.constructorSlot >= 0)
        env->slots[c.constructorSlot] = f;
    if (c.newTargetSlot >= 0)
        env->slots[c.newTargetSlot] = construct ? obj(newTarget ? newTarget : fn) : Value{};
    if (c.argumentsSlot >= 0)
        env->slots[c.argumentsSlot] = c.needsArguments ? makeArguments(c, f, env, args) : Value{};
    if (agent.eagerWeakRefs) [[unlikely]]
        releaseCopiedArguments(frames.size(), args);
    if (c.generator || c.async)
        return startResumable(fn, env, self);
    auto value = execute(fn->functionIndex(), env, construct, f, self, entry, nullptr, escape);
    if (construct && escape && *escape)
        return {};
    if (derived && !value.is(Tag::Object)) {
        if (!value.is(Tag::Undefined))
            (constructionCaller ? *constructionCaller : *this).error("TypeError", "derived constructor returned a primitive");
        self = env->slots[c.thisSlot];
        if (self.is(Tag::Empty))
            (constructionCaller ? *constructionCaller : *this).error("ReferenceError", "super constructor has not been called");
    }
    return construct && !value.is(Tag::Object) ? self : value;
}
Value Machine::makeArguments(const Code &c, Value f, Env *env, std::span<const Value> args) {
    auto *a = make(Flavor::Arguments, objectProto);
    a->define(iteratorKeyName, intrinsicArrayValues(), false);
    a->elements.assign(heap.allocationBudget(), args.begin(), args.end());
    a->define("length", Value::number(args.size()), false);
    auto &state = payload<ArgumentsObject>(a);
    state.environment = env;
    if (!c.strict && c.restSlot < 0 && !c.parameterDefaults) {
        a->define("callee", f, false);
        if (!env || c.parameterSlots.empty())
            return obj(a);
        state.map.assign(args.size(), -1);
        std::vector<bool> seen(env->slots.size());
        for (size_t i = c.parameterSlots.size(); i-- > 0;) {
            int slot = c.parameterSlots[i];
            if (!seen[slot] && i < args.size())
                state.map[i] = slot;
            seen[slot] = true;
        }
    } else {
        globalInitializers.load(IntrinsicFamily::RestrictedAccessors);
        a->define("callee", {}, false, false, false);
        auto *d = a->findProperty("callee");
        d->setAccessor(true);
        d->getter() = d->setter() = throwTypeError;
    }
    return obj(a);
}
bool Machine::advance(Object *it, Value &v) {
    auto &state = payload<IteratorObject>(it);
    auto target = state.target;
    if (!state.values) {
        auto &enumeration = *state.enumeration;
        if (!enumeration.snapshot)
            return advanceEnumeration(it, v);
        const auto &names = enumeration.names;
        while (state.cursor < names.size() && target.is(Tag::Object) &&
               !has(target.object(), names[state.cursor]))
            ++state.cursor;
        if (state.cursor == names.size())
            return false;
        v = text(names[state.cursor++]);
        return true;
    }
    if (target.nullish())
        return false;
    if (state.iteration == IteratorState::SynchronousRecord) {
        ProtectedCall guard(protectedDepth);
        if (target.is(Tag::Object) && target.object()->flavor == Flavor::Continuation &&
            state.next.is(Tag::Object) && state.next.object()->flavor == Flavor::Native &&
            state.next.object()->functionIndex() == int(Native::GeneratorNext)) {
            auto *generator = static_cast<Continuation *>(target.object());
            if (!generator->async && generator->generator) {
                auto result = resumeContinuation(generator, ResumeKind::Next, {});
                if (generator->pause == Pause::Done) {
                    state.target = {};
                    return false;
                }
                if (generator->pause != Pause::Delegating) {
                    v = result;
                    return true;
                }
                // Delegation can expose the underlying iterator's result object.
                if (truth(get(result, "done"))) {
                    state.target = {};
                    return false;
                }
                v = get(result, "value");
                return true;
            }
        }
        auto result = call(state.next, target, {});
        if (!result.is(Tag::Object))
            error("TypeError", "iterator result must be an object");
        if (truth(get(result, "done"))) {
            state.target = {};
            return false;
        }
        v = get(result, "value");
        return true;
    }
    if (state.iteration > 0 && state.iteration < IteratorState::SynchronousRecord) {
        auto &cursor = static_cast<CollectionIteratorObject *>(it)->order;
        if (const auto *entry = cursor.next()) {
            const auto [k, val] = *entry;
            if (state.iteration == 3) {
                Value pair[] = {k, val};
                v = array(pair);
            } else
                v = state.iteration == 1 ? k : val;
            return true;
        }
        cursor.detach();
        state.target = {};
        return false;
    }
    if (target.is(Tag::String)) {
        const auto s = target.string();
        if (state.cursor >= s.size()) {
            state.target = {};
            return false;
        }
        auto j = state.cursor++;
        if (s[j] >= 0xd800 && s[j] <= 0xdbff && state.cursor < s.size() && s[state.cursor] >= 0xdc00 &&
            s[state.cursor] <= 0xdfff)
            ++state.cursor;
        v = string(std::u16string(s.substr(j, state.cursor - j)));
        return true;
    }
    const auto index = state.cursor;
    auto *object = target.object();
    auto *view = payloadIf<ViewObject>(object);
    uint64_t length;
    if (object->flavor == Flavor::Array)
        length = object->length;
    else if (view) {
        if (view->outOfBounds())
            error("TypeError", "iterator view is out of bounds");
        length = view->length();
    } else
        length = arrayLikeLength(target);
    if (index >= length) {
        state.target = {};
        return false;
    }
    state.cursor = index + 1;
    const auto key = Value::number(index);
    v = state.iteration == IteratorState::IndexedKeys ? key
        : view ? typedElement(*view, uint32_t(index)) : getIndex(target, key);
    if (state.iteration == IteratorState::IndexedEntries) {
        Value pair[] = {key, v};
        v = array(pair);
    }
    return true;
}
const std::string &Machine::currentFile() const {
    if (!frames.empty())
        return program.sourceFile(program.functions[frames.back()->code].origin);
    return program.file;
}
std::string Machine::uncaughtMessage(Signal signal, std::string_view filename) {
    std::string message = "uncaught exception";
    try {
        message = key(signal.value);
    } catch (const Signal &) {
    }
    if (!program.keepSourceLocations)
        return message;
    return std::string(filename.empty() ? program.file : filename) + ":" + std::to_string(signal.line) + ": " + message;
}
[[noreturn]] void Machine::uncaught(Signal signal, std::string_view filename) {
    throw Error(uncaughtMessage(signal, filename));
}
void Machine::includeScript(std::string_view source, std::string_view filename, bool forceStrict) {
    int entry = appendScript(program, source, filename, false, false, forceStrict);
    synchronizeProgramCaches();
    try {
        installHostGlobals();
        execute(entry, instantiateScript(entry));
        hasDynamicGlobals = true;
    } catch (const Signal &signal) {
        uncaught(signal, filename);
    }
}
void Machine::runSource(std::string_view source, std::string_view filename, bool module, bool linkOnly, bool forceStrict,
                        bool drainJobs) {
    runSourceEntry(compileSource(source, filename, module, forceStrict), filename, module, linkOnly, drainJobs);
}
int Machine::compileSource(std::string_view source, std::string_view filename, bool module, bool forceStrict) {
    if (program.file.empty())
        program.file = filename;
    int entry;
    if (module) {
        if (!modules)
            modules = std::make_unique<ModuleGraph>(program, agent.allowHostModules, agent.moduleLoader);
        entry = modules->loadRoot(source, filename);
    } else
        entry = appendScript(program, source, filename, false, false, forceStrict);
    synchronizeProgramCaches();
    return entry;
}
void Machine::runSourceEntry(int entry, std::string_view filename, bool module, bool linkOnly, bool drainJobs) {
    if (module) {
        runModule(entry, false, linkOnly, filename);
        return;
    }
    // Other entries in this realm resolve these lexical declarations by name.
    const auto &layout = program.layouts[program.functions[entry].layout];
    if (!layout.lexicalDeclarations.empty())
        hasDynamicGlobals = true;
    run(entry, false, filename, drainJobs);
}
void Machine::run(int entry, bool prelude, std::string_view filename, bool drainJobs) {
    checkAgentStop();
    try {
        installHostGlobals();
        if (prelude) {
            execute(0, instantiateScript(0));
            hasDynamicGlobals = true;
        }
        if (entry >= 0)
            execute(entry, instantiateScript(entry));
        if (drainJobs) {
            drainPromiseJobs();
            reportRejections();
        } else {
            finishScriptTurn();
        }
    } catch (const Signal &signal) {
        if (!drainJobs) {
            auto message = uncaughtMessage(signal, filename);
            keptObjects.clear();
            throw Error(std::move(message));
        }
        uncaught(signal, filename);
    }
}
void Machine::runModule(std::unique_ptr<ModuleGraph> graph, int id, bool prelude, bool linkOnly) {
    modules = std::move(graph);
    runModule(id, prelude, linkOnly);
}
Value Machine::startModule(int id, bool prelude, bool linkOnly) {
    modules->link(*this, id);
    if (linkOnly)
        return {};
    modules->selectEntry(id, agent.moduleEntry);
    if (prelude) {
        execute(0, instantiateScript(0));
        hasDynamicGlobals = true;
    }
    auto root = modules->evaluate(*this, id);
    auto *promise = static_cast<PromiseObject *>(root.object());
    promise->handled = true;
    if (promise->rejectionId)
        pendingRejections.erase(promise->rejectionId);
    return root;
}
void Machine::runModule(int id, bool prelude, bool linkOnly, std::string_view filename) {
    checkAgentStop();
    try {
        installHostGlobals();
        auto root = startModule(id, prelude, linkOnly);
        if (linkOnly)
            return;
        auto *promise = static_cast<PromiseObject *>(root.object());
        drainPromiseJobs();
        if (promise->state == PromiseObject::State::Rejected)
            throw Signal{promise->result, currentLine()};
        if (promise->state == PromiseObject::State::Pending)
            error("TypeError", "module evaluation did not settle");
        reportRejections();
    } catch (const Signal &signal) {
        uncaught(signal, filename);
    }
}
Value Machine::closure(int code, Env *environment) {
    auto *function = make(Flavor::Function, functionProto);
    function->setFunctionIndex(code);
    auto &target = program.functions[code];
    auto &state = payload<FunctionObject>(function);
    state.body = &target;
    // These leaf bodies read only their own frame or the function's own name.
    // The generic path used by constructors does not need an outer scope either.
    state.environment = target.returnsSelf || target.hasNumericLeaf() ? nullptr : environment;
    for (auto *scope = state.environment; scope && !scope->retainedByClosure; scope = scope->parent)
        scope->retainedByClosure = true;
    state.nameScopePending = target.nameLayout >= 0;
    state.propertiesPending = true;
    state.constructible =
        !target.arrow && (target.functionKind == FunctionKind::Ordinary ||
                          target.functionKind == FunctionKind::BaseConstructor ||
                          target.functionKind == FunctionKind::DerivedConstructor ||
                          target.functionKind == FunctionKind::DefaultDerived);
    if (target.generator || target.async)
        configureResumable(function, target);
    return obj(function);
}
Env *Machine::initializeFunctionNameScope(Object *function, FunctionState &state) {
    const int layout = scriptBody(function).nameLayout;
    auto *environment = heap.makeEnvironment(state.environment, layout, 1);
    environment->slots[0] = obj(function);
    state.environment = environment;
    state.nameScopePending = false;
    return environment;
}
} // namespace rockjs
