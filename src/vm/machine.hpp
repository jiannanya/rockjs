#pragma once
#include "compiler/bytecode.hpp"
#include "rockjs/engine.hpp"
#include "runtime/data_view.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/output.hpp"
#include "runtime/promise.hpp"
#include "runtime/typed_methods.hpp"
#include "vm/continuation.hpp"
#include "vm/lookup_cache.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iosfwd>
#include <map>
#include <random>
#include <type_traits>
#include <unordered_set>
namespace rockjs {
class ModuleGraph;
struct ValueGraph;
struct JsonPrimitiveArray;
struct HostExport;
struct SyntaxError;
struct ErrorLocation {
    std::string_view source;
    size_t line, column;
    bool stackFirst = false;
};
enum class ElementType;
enum class FileStream;
enum class DateFormat;
enum class PropertyFailure;
enum class Native {
    ThrowRestricted,
    Print,
    Object,
    Array,
    Number,
    String,
    Boolean,
    Error,
    TypeError,
    RangeError,
    EvalError,
    URIError,
    ReferenceError,
    ObjectText,
    ValueOf,
    HasOwn,
    LookupGetter,
    LookupSetter,
    Keys,
    OwnNames,
    OwnSymbols,
    ReflectKeys,
    Values,
    Entries,
    FromEntries,
    GroupObject,
    GroupMap,
    Assign,
    Descriptors,
    DefineProperties,
    PropertyEnumerable,
    PreventExtensions,
    IsExtensible,
    Seal,
    Freeze,
    IsSealed,
    IsFrozen,
    Create,
    GetPrototype,
    ProtoGet,
    ProtoSet,
    IsPrototypeOf,
    ObjectLocale,
    ReflectHas,
    ReflectDelete,
    ReflectGet,
    ReflectDescribe,
    ReflectSet,
    ReflectDefine,
    ReflectApply,
    ReflectConstruct,
    ReflectGetPrototype,
    ReflectSetPrototype,
    ReflectIsExtensible,
    ReflectPreventExtensions,
    SetPrototype,
    Is,
    IsArray,
    Push,
    Pop,
    Join,
    Slice,
    IndexOf,
    LastIndexOf,
    ArrayIncludes,
    Shift,
    ArrayConcat,
    Unshift,
    Reverse,
    CopyWithin,
    Splice,
    ToSpliced,
    ToReversed,
    ArrayWith,
    ArrayAt,
    Some,
    Every,
    Find,
    FindIndex,
    FindLast,
    FindLastIndex,
    Filter,
    ReduceRight,
    Map,
    ForEach,
    Reduce,
    Fill,
    StrIndex,
    StrLastIndex,
    StrConcat,
    StrAt,
    CodePoint,
    FromCodePoint,
    PadStart,
    PadEnd,
    TrimStart,
    TrimEnd,
    IsWellFormed,
    ToWellFormed,
    ArrayText,
    CharAt,
    CharCode,
    StrSlice,
    Repeat,
    Upper,
    Lower,
    Trim,
    Abs,
    Floor,
    Ceil,
    Trunc,
    Round,
    Sqrt,
    Min,
    Max,
    Pow,
    IsNaN,
    IsFinite,
    IsInteger,
    IsSafeInteger,
    Bind,
    OrdinaryInstance,
    SymbolFor,
    SymbolKeyFor,
    SymbolDescription,
    Call,
    Apply,
    StringText,
    NumberText,
    BooleanText,
    BigText,
    SymbolText,
    StringValue,
    NumberValue,
    BooleanValue,
    BigValue,
    SymbolValue,
    ViewTag,
    ErrorText,
    BigIntFn,
    SymbolFn,
    CoerciveNaN,
    CoerciveFinite,
    SyntaxError,
    Eval,
    Descriptor,
    Describe,
    HasOwnStatic,
    Date,
    DateNow,
    DateText,
    DateLocale,
    DateLocaleDay,
    DateLocaleTime,
    BigLocale,
    NumberLocale,
    ISOText,
    DateTime,
    GetFullYear,
    GetMonth,
    GetDate,
    GetDay,
    GetHours,
    GetMinutes,
    GetSeconds,
    GetMilliseconds,
    GetUTCFullYear,
    GetUTCMonth,
    GetUTCDate,
    GetUTCDay,
    GetUTCHours,
    GetUTCMinutes,
    GetUTCSeconds,
    GetUTCMilliseconds,
    SetFullYear,
    SetMonth,
    SetDate,
    SetHours,
    SetMinutes,
    SetSeconds,
    SetMilliseconds,
    SetUTCFullYear,
    SetUTCMonth,
    SetUTCDate,
    SetUTCHours,
    SetUTCMinutes,
    SetUTCSeconds,
    SetUTCMilliseconds,
    SetYear,
    GetYear,
    SetTime,
    DateUTC,
    GetTimezoneOffset,
    DateJSON,
    DateDayText,
    DateTimeText,
    DatePrimitive,
    Log2,
    RegExp,
    RegCompile,
    RegEscape,
    RegMatch,
    RegSearch,
    RegReplace,
    RegSplit,
    RegExec,
    RegTest,
    RegText,
    RegSource,
    RegFlags,
    RegIndices,
    RegGlobal,
    RegIgnoreCase,
    RegMultiline,
    RegDotAll,
    RegUnicode,
    RegUnicodeSets,
    RegSticky,
    StrMatch,
    StrSearch,
    StrReplace,
    StrReplaceAll,
    JsonParse,
    JsonStringify,
    Clock,
    FileOpen,
    FileRead,
    FilePuts,
    FileClose,
    ToFixed,
    Starts,
    Ends,
    Includes,
    Substring,
    FromCharCode,
    ParseInt,
    ParseFloat,
    BufferCtor,
    I8Ctor,
    U8Ctor,
    ClampCtor,
    I16Ctor,
    U16Ctor,
    I32Ctor,
    U32Ctor,
    F32Ctor,
    F64Ctor,
    F16Ctor,
    BigI64Ctor,
    BigU64Ctor,
    AbstractTypedCtor,
    IsView,
    BufferSize,
    BufferSlice,
    ViewLength,
    ViewBuffer,
    ViewOffset,
    ViewSize,
    ViewSet,
    Subarray,
    ViewSlice,
    Uint8FromBase64,
    Uint8FromHex,
    Uint8SetFromBase64,
    Uint8SetFromHex,
    Uint8ToBase64,
    Uint8ToHex,
    HostDetachBuffer,
    HostCreateRealm,
    HostEvalScript,
    HostCollectGarbage,
    HostAgentStart,
    HostAgentBroadcast,
    HostAgentGetReport,
    HostAgentReceive,
    HostAgentReport,
    HostAgentLeaving,
    HostAgentSleep,
    HostCodePointRange,
    HostHTMLDDA,
    BufferResize,
    BufferResizable,
    BufferMax,
    BufferDetached,
    BufferTransfer,
    BufferTransferFixed,
    BufferImmutable,
    BufferSliceImmutable,
    BufferTransferImmutable,
    TypedFrom,
    TypedOf,
    TypedMethodFirst,
    TypedMethodLast = TypedMethodFirst + int(TypedMethod::Count) - 1,
    SharedBufferCtor,
    SharedBufferSize,
    SharedBufferMax,
    SharedBufferGrowable,
    SharedBufferGrow,
    SharedBufferSlice,
    DataViewCtor,
    DataViewBuffer,
    DataViewLength,
    DataViewOffset,
    DataGetFirst,
    DataGetLast = DataGetFirst + int(dataFormats.size()) - 1,
    DataSetFirst,
    DataSetLast = DataSetFirst + int(dataFormats.size()) - 1,
    ArrayValues,
    ArrayKeys,
    ArrayEntries,
    StringValues,
    IteratorSelf,
    ArrayFrom,
    ArrayLocale,
    FunctionCtor,
    FunctionText,
    Noop,
    MapCtor,
    SetCtor,
    WeakMapCtor,
    WeakSetCtor,
    CollectionPut,
    CollectionGet,
    CollectionHas,
    CollectionDelete,
    CollectionClear,
    CollectionKeys,
    CollectionValues,
    CollectionEntries,
    CollectionEach,
    ArrayIteratorNext,
    StringIteratorNext,
    MapIteratorNext,
    SetIteratorNext,
    CollectionSize,
    WeakRefCtor,
    WeakDeref,
    FinalizationCtor,
    FinalizationRegister,
    FinalizationUnregister,
    Random,
    Sort,
    ToSorted,
    StrSplit,
    StrRaw,
    Substr,
    StrAnchor,
    StrBig,
    StrBlink,
    StrBold,
    StrFixed,
    StrFontcolor,
    StrFontsize,
    StrItalics,
    StrLink,
    StrSmall,
    StrStrike,
    StrSub,
    StrSup,
    DateParse,
    UTCText,
    ToPrecision,
    ToExponential,
    Atan2,
    Log,
    Exp,
    Sin,
    Cos,
    Tan,
    Asin,
    Acos,
    Atan,
    Sinh,
    Cosh,
    Tanh,
    Asinh,
    Acosh,
    Atanh,
    Log10,
    Log1p,
    Expm1,
    Cbrt,
    AggregateError,
    GeneratorFunctionCtor,
    AsyncFunctionCtor,
    AsyncGeneratorFunctionCtor,
    GeneratorNext,
    GeneratorReturn,
    GeneratorThrow,
    AsyncGeneratorNext,
    AsyncGeneratorReturn,
    AsyncGeneratorThrow,
    AwaitFulfilled,
    AwaitRejected,
    AsyncIteratorValue,
    AsyncIteratorReject,
    IteratorCtor,
    IteratorFrom,
    IteratorConcat,
    IteratorZip,
    IteratorZipKeyed,
    IteratorMap,
    IteratorFilter,
    IteratorFlatMap,
    IteratorDrop,
    IteratorTake,
    IteratorSome,
    IteratorEvery,
    IteratorFind,
    IteratorReduce,
    IteratorForEach,
    IteratorToArray,
    IteratorHelperNext,
    IteratorHelperReturn,
    IteratorWrapperNext,
    IteratorWrapperReturn,
    IteratorCtorGet,
    IteratorCtorSet,
    IteratorTagGet,
    IteratorTagSet,
    IteratorDispose,
    ProxyCtor,
    ProxyRevocable,
    ProxyRevoke,
    PromiseCtor,
    PromiseResolve,
    PromiseReject,
    PromiseThen,
    PromiseCatch,
    PromiseFinally,
    PromiseWithResolvers,
    PromiseTry,
    PromiseResolveFunction,
    PromiseRejectFunction,
    PromiseCapabilityExecutor,
    PromiseFinallyFulfill,
    PromiseFinallyReject,
    PromiseReturn,
    PromiseThrow,
    PromiseAll,
    PromiseRace,
    PromiseAny,
    PromiseAllSettled,
    PromiseAllElement,
    PromiseAnyElement,
    PromiseSettledFulfill,
    PromiseSettledReject,
    ModuleFulfilled,
    ModuleRejected,
    ModuleImported,
    ModuleDeferredDependency,
    AtomicAdd,
    AtomicAnd,
    AtomicCompareExchange,
    AtomicExchange,
    AtomicIsLockFree,
    AtomicLoad,
    AtomicNotify,
    AtomicOr,
    AtomicPause,
    AtomicStore,
    AtomicSub,
    AtomicWait,
    AtomicWaitAsync,
    AtomicXor,
    SetUnion,
    SetIntersection,
    SetDifference,
    SetSymmetricDifference,
    SetIsSubset,
    SetIsSuperset,
    SetIsDisjoint,
    RegMatchAll,
    StrMatchAll,
    RegIteratorNext,
    ArrayOf,
    ArrayFlat,
    ArrayFlatMap,
    MathClz32,
    MathF16Round,
    MathFRound,
    MathHypot,
    MathIMul,
    MathSign,
    MathSumPrecise,
    EncodeURI,
    EncodeURIComponent,
    DecodeURI,
    DecodeURIComponent,
    MapGetOrInsert,
    MapGetOrInsertComputed,
    WeakMapGetOrInsert,
    WeakMapGetOrInsertComputed,
    BigIntAsIntN,
    BigIntAsUintN,
    Escape,
    Unescape,
    DefineGetter,
    DefineSetter,
    ErrorIsError,
    JsonRaw,
    JsonIsRaw,
    StrNormalize,
    StrLocaleCompare,
    SuppressedError,
    DisposableCtor,
    DisposableDispose,
    DisposableDisposed,
    DisposableUse,
    DisposableAdopt,
    DisposableDefer,
    DisposableMove,
    AsyncDisposableCtor,
    AsyncDisposableDispose,
    AsyncDisposableDisposed,
    AsyncDisposableUse,
    AsyncDisposableAdopt,
    AsyncDisposableDefer,
    AsyncDisposableMove,
    AsyncIteratorDispose,
    DisposalFulfilled,
    DisposalRejected,
    DisposalSyncFallback,
    StdEvalScript,
    StdLoadScript,
    StdLoadFile,
    StdCollect,
    StdGetEnv,
    StdGetEnvironment,
    StdSetEnv,
    StdUnsetEnv,
    StdStrError,
    StdPuts,
    StdParseExtJson,
    StdPrintf,
    StdSprintf,
    StdUrlGet,
    StdExit,
    OsGetCwd,
    OsChdir,
    OsMkdir,
    OsRemove,
    OsRename,
    OsRealPath,
    OsReadDir,
    OsSetTimeout,
    OsClearTimeout,
    OsSleep,
    OsSleepAsync,
    OsOpen,
    OsClose,
    OsSeek,
    OsRead,
    OsWrite,
    OsIsTty,
    OsTtySize,
    OsTtyRaw,
    OsDup,
    OsDup2,
    OsPipe,
    OsGetPid,
    OsStat,
    OsLstat,
    OsSymlink,
    OsReadlink,
    OsUtimes,
    OsSetReadHandler,
    OsSetWriteHandler,
    OsExec,
    OsWaitPid,
    OsSignal,
    OsKill,
    FileTmp,
    FileFdOpen,
    FilePipeOpen,
    FileFlush,
    FileTell,
    FileTellBig,
    FileSeek,
    FileEof,
    FileDescriptor,
    FileError,
    FileClearError,
    FileReadBytes,
    FileWriteBytes,
    FileGetLine,
    FileGetByte,
    FilePutByte,
    FilePrintf,
    WorkerCtor,
    WorkerPost,
    WorkerGetMessage,
    WorkerSetMessage,
    StdInspect,
    InternalError,
    FunctionFileName,
    FunctionLineNumber,
    FunctionColumnNumber,
    HostCallback,
    ShadowRealmCtor,
    ShadowRealmEvaluate,
    ShadowRealmImport,
    ShadowRealmWrappedCall,
    ShadowRealmImportGet,
    ShadowRealmImportReject,
    AbstractModuleSourceCtor,
    AbstractModuleSourceTag,
    ArrayFromAsync,
    ArrayFromAsyncFulfilled,
    ArrayFromAsyncRejected,
    HostConstructor,
    RegLegacyInput,
    RegLegacySetInput,
    RegLegacyMatch,
    RegLegacyParen,
    RegLegacyLeft,
    RegLegacyRight,
    RegLegacyCapture1,
    RegLegacyCapture2,
    RegLegacyCapture3,
    RegLegacyCapture4,
    RegLegacyCapture5,
    RegLegacyCapture6,
    RegLegacyCapture7,
    RegLegacyCapture8,
    RegLegacyCapture9
};

inline bool hasPrimitiveTypedCall(Native id) {
    return (id >= Native::ViewSet && id <= Native::ViewSlice) ||
           (id >= Native::TypedMethodFirst && id <= Native::TypedMethodLast);
}

// The caller has already evaluated the receiver, property lookup and arguments.
// These particular native functions neither coerce operands nor invoke script.
inline bool canDiscardNativeResult(Native native) {
    return native == Native::DateNow || native == Native::IsNaN || native == Native::IsFinite ||
           native == Native::IsInteger || native == Native::IsSafeInteger;
}
inline bool isDynamicFunctionConstructor(Native native) {
    return native == Native::FunctionCtor ||
           (native >= Native::GeneratorFunctionCtor && native <= Native::AsyncGeneratorFunctionCtor);
}

struct Signal {
    Value value;
    int line;
};
struct BindingReference;
struct Agent;
struct HostCallable;
struct RealmRecord;
struct AtomicWaiter;
struct DisposableRecords;
class StackBudget;
struct MethodDeclaration {
    const char *name;
    Native method;
    int arity = 0;
};
using IntrinsicExports = std::vector<std::pair<const char *, Value>>;
class Machine {
    friend class SerializableFields;
    friend class BinaryJsonReader;
    friend class NativeArchiveReader;
    friend Value createBinaryJsonExport(Machine &, const HostExport &);
    friend class BinaryJsonFunction;
    friend class Context;
    friend class ModuleGraph;
    friend struct CompiledImageAccess;
    friend struct Agent;
    friend struct RealmRecord;
    friend struct ArrayFromAsyncState;
    Agent &agent;
    StackBudget *stackBudget;
    const size_t stackProbeDepth;
    const bool &hasMultipleRealms;
    RealmCell *realmRecord = nullptr;
    enum class RealmHost { None, Test262, Embedding };
    Machine &createChildRealm(RealmHost);
    Value createRealm();
    Object *shadowRealmPrototype = nullptr;
    void installShadowRealm(IntrinsicExports &);
    Value shadowRealmBuiltin(Native, Value, std::span<const Value>, Object *newTarget, Cell *closure);
    Value wrapRealmValue(Value, Machine &destination);
    Value callWrappedRealmFunction(Value target, Value receiver, std::span<const Value> args);
    Machine *functionRealm(Object *) const;
    Machine &constructorRealm(Object *);
    Object *intrinsicPrototype(Native);
    bool usesCurrentRealm(Object *function) const {
        return !hasMultipleRealms || functionRealm(function) == this;
    }
    Value callInRealm(Machine &, Value, Value, std::span<const Value>, bool, Object *);
    void traceRoots(Marker &);
    void discardWeakCaches();
    std::unique_ptr<ModuleGraph> modules;
    Value closure(int, Env *);
    void compileScriptBody(Object *);
    const Code *specializableBody(Value);
    const Code *arrayCallbackBody(Value);
    // Lowering a cold callee can append loops, invalidating a caller's
    // plan. Retry in ordinary bytecode before reading the plan again.
    template <typename Plan>
    const Code *loopCallee(Value value, const std::vector<Plan> &plans) {
        const auto count = plans.size();
        const auto *body = specializableBody(value);
        return plans.size() == count ? body : nullptr;
    }
    Env *initializeFunctionNameScope(Object *, FunctionState &);
    Env *functionEnvironment(Object *function) {
        auto &state = payload<FunctionObject>(function);
        if (state.nameScopePending) [[unlikely]]
            return initializeFunctionNameScope(function, state);
        return state.environment;
    }
    Value importModule(Value, Value, int referringModule, ModulePhase);
    Value importModuleFromHost(std::string_view referrer, std::string_view specifier);
    void finishImport(const PromiseJob &);
    void finishImport(PromiseCapability, std::string_view referrer, const std::string &specifier,
                      ModuleType, ModulePhase);
    void completeDeferredImport(int module, Value resolve);
    void synchronizeAtomCaches();
    void synchronizeProgramCaches();
    Value startModule(int entry, bool prelude, bool linkOnly);
    bool hasNativeStackLimit() const { return stackBudget != nullptr; }
    bool checkStackLimits(std::optional<Signal> *);
    bool checkDeepStack(size_t depth, std::optional<Signal> * = nullptr);
    bool stackOverflow(std::optional<Signal> *);
    bool checkNativeStack(std::optional<Signal> *escape = nullptr) {
        if (hasNativeStackLimit() || frames.size() >= stackProbeDepth || protectedDepth >= int(stackProbeDepth)) [[unlikely]]
            return checkStackLimits(escape);
        return true;
    }
    void runModule(int entry, bool prelude, bool linkOnly, std::string_view filename = {});
    Env *instantiateScript(int code);
    void materializeScriptFunction(Property &);
    struct ScriptEvaluation {
        std::string source, filename;
        int code = -1;
        bool async = false, strict = false, barrier = false;
    };
    LookupCache<ScriptEvaluation, 16> scriptEvaluations;
    int compileScriptEvaluation(std::string_view, std::string_view, bool async, bool forceStrict,
                                bool backtraceBarrier);
    Value evaluateScript(Value source, bool async = false, std::string_view filename = "<evalScript>",
                         bool backtraceBarrier = false, bool forceStrict = false);
    Value evaluateScriptSource(std::string_view source, bool async, std::string_view filename,
                               bool backtraceBarrier, bool forceStrict);
    Value evaluateScriptSource(std::string_view source, bool async, std::string_view filename,
                               bool backtraceBarrier, bool forceStrict, const Value *receiver);
    struct ScriptBinding { Env *env = nullptr; int slot = -1; };
    ScriptBinding findScriptBinding(int name) const;
    std::optional<Value> readRuntimeBinding(Env *, int name);
    Value readGlobalProperty(int name, bool required);
    void writeGlobalProperty(int name, Value, bool strict);
    Value readGlobalName(Env *, int name);
    void writeGlobalName(Env *, int name, Value, bool strict);
    Value resolveGlobalReference(Env *, int name);
    Value readAssignmentReference(Value, int name, bool strict);
    void writeAssignmentReference(Value, int name, Value assigned, bool strict);
    bool writeRuntimeBinding(Env *, int name, Value);
    std::string uncaughtMessage(Signal, std::string_view filename);
    [[noreturn]] void uncaught(Signal, std::string_view filename = {});
    const std::string &currentFile() const;
    int currentLine() const { return frames.empty() ? 1 : program.locationAt(frames.back()->line).line; }
    Value resolveBinding(Env *, int, bool withWrite, bool strict);
    Value readBinding(const BindingReference &, bool strict, bool allowUnresolved = false);
    void writeBinding(const BindingReference &, Value, bool);
    enum class BindingFailure {
        Missing, Uninitialized, ReadOnly, Redeclaration, RestrictedGlobal, EvalConflict,
        GlobalFunction, GlobalVariable, GlobalEval
    };
    [[noreturn]] void bindingError(BindingFailure, int name);
    [[noreturn]] void uninitializedRead(const Env *, int slot);
    [[noreturn]] void uninitializedWrite(const Layout &, int slot);
    bool deleteBinding(const BindingReference &);
    static constexpr size_t maxApplyArguments = 65534;
    Program &program;
    Env *globalEnv = nullptr;
    struct ScriptClosure { Env *environment; int code; };
    std::vector<ScriptClosure> scriptClosures;
    Value throwTypeError;
    std::array<Value, size_t(Tag::Object) + 1> typeNames;
    Value functionTypeName;
    Value typeName(Value);
    struct LegacyRegExp {
        // Keep only the subject, an independently settable input and the
        // observable ranges. Neither match arrays nor scratch buffers escape.
        Value subject, input;
        RegexMatch::Range match{}, lastParen{};
        std::array<RegexMatch::Range, 9> captures{};
    };
    std::unique_ptr<LegacyRegExp> legacyRegExp;
    void installLegacyRegExp();
    void recordRegExpMatch(const RegExpState &, Value, const RegexMatch &);
    Value legacyRegExpProperty(Native, Value, Value);
    RegexScratch regexScratch;
    struct CachedRegExpSubject {
        String *source = nullptr;
        std::u16string text;
    } regexSubject;
    std::weak_ptr<const Regex> regexGroupsPattern;
    Shape *regexGroupsShape = nullptr;
    Shape *regexpGroupShape(const std::shared_ptr<const Regex> &);
    const uint32_t realmIdentity;
    bool standardLibrary;
    bool installedHostGlobals = false;
    const std::atomic<bool> *stopAgent = nullptr;
    [[noreturn]] void interruptAgent() const;
    void checkAgentStop() const {
        if (stopAgent && stopAgent->load(std::memory_order_relaxed)) [[unlikely]]
            interruptAgent();
    }
    bool hasDynamicGlobals = false;
    std::vector<Property *> globalCache;
    Property *cachedGlobal(int id) {
        auto *&entry = globalCache[id];
        if (!entry)
            entry = global->findProperty(program.strings[id]);
        return entry;
    }
    // Entries are weak. Collection clears them before reclaiming objects.
    struct NamedEntry {
        Object *owner = nullptr;
        uint64_t revision = 0;
        int name = -1;
        Property *property = nullptr;
    };
    LookupCache<NamedEntry, 256> namedCache{};
    struct InstanceEntry {
        Object *constructor = nullptr;
        uint64_t revision = 0;
        bool inherits = false;
    };
    LookupCache<InstanceEntry, 64> instanceChecks;
    uint64_t collectionEpoch = 1;
    TypedCopyRecord lastTypedCopy;
    TypedEdits typedEdits;
    TypedConversion typedConversion;
    TypedSearch typedSearch;
    Shape &emptyShape;
    struct ShapeEntry {
        Shape *shape = nullptr;
        int key = -1, offset = -1;
    };
    LookupCache<ShapeEntry, 512> shapeCache{};
    int shapedOffset(Shape *, int);
    // Strings are immutable. Keep only a weak identity and a shape-relative
    // slot, never the property value. A different shape must miss.
    struct ComputedField {
        const String *name = nullptr;
        const Shape *shape = nullptr;
        int offset = -1;
    };
    LookupCache<ComputedField, 16> computedFields;
    int computedOffset(const Shape *shape, const String *name) {
        const auto bits = reinterpret_cast<uintptr_t>(name);
        auto &entry = computedFields[(bits >> 4) ^ (bits >> 10)];
        if (entry.name != name || entry.shape != shape)
            entry = {name, shape, shape->findFlatString(*name)};
        return entry.offset;
    }
    struct ShapeKeys {
        const Shape *shape = nullptr;
        LiteralValues *values = nullptr;
    };
    static constexpr size_t shapeKeysCapacity = 256;
    static size_t shapeKeysSlot(const Shape &shape) {
        const auto address = reinterpret_cast<uintptr_t>(&shape);
        return ((address >> 4) ^ (address >> 13)) % shapeKeysCapacity;
    }
    std::unique_ptr<std::array<ShapeKeys, shapeKeysCapacity>> shapeKeys;
    Value enumerableShapeKeys(const Shape &);
    std::optional<Value> readFieldChoice(const FieldChoice &, Value, std::span<const Value>);
    int fieldOffset(Shape *shape, int key, const FieldSite &site) {
        if (site.shape != shape) {
            site.offset = shapedOffset(shape, key);
            site.shape = shape;
        }
        return site.offset;
    }
    // Reads of shaped records never have to detach shared literal storage.
    // A pointer returned for reading is valid only up to the next write.
    const Value *siteDataField(Object *o, int key, const FieldSite &site) {
        if (auto *shape = o->shape()) {
            const int slot = fieldOffset(shape, key, site);
            if (slot >= 0)
                return &o->elements[slot];
            o = o->prototype;
        }
        return ordinaryDataField(o, key);
    }
    Value *writableSiteField(Object *o, int key, const FieldSite &site) {
        if (auto *shape = o->shape()) {
            const int slot = fieldOffset(shape, key, site);
            if (slot < 0 || !shape->writable(unsigned(slot)))
                return nullptr;
            return &o->elements.edit(heap.allocationBudget())[slot];
        }
        return writableDataField(o, key);
    }
    struct Transition {
        Shape *from = nullptr;
        int key = -1;
        Shape *to = nullptr;
    };
    LookupCache<Transition, 256> transitions{};
    void defineNamed(Object *, int, Value);
    struct LiteralLayout {
        Shape *instance = nullptr;
        Shape *writablePrototype = nullptr;
        // The direct prototype is weak and cleared before GC. Both dictionary
        // revisions guard absence only. Cached shapes have immutable descriptors.
        Object *checkedPrototype = nullptr;
        Shape *checkedShape = nullptr;
        uint64_t prototypeRevision = 0, rootRevision = 0;
        LiteralValues *constants = nullptr;
    };
    std::vector<LiteralLayout> literalShapes;
    std::array<Shape *, 2> descriptorShapes{};
    std::optional<uint64_t> descriptorPrototypeRevision;
    Shape *literalShape(int site);
    Value readLiteralOperand(Operand);
    LiteralValues *makeLiteralValues(std::span<const Operand>);
    Value makeSharedArray(LiteralValues &);
    bool canInitializeFields(Object *, std::span<const int>, LiteralLayout &);
    bool initializeLiteralFields(const FieldInitialization &, Env *);
    static constexpr size_t retainedLiteralElements = 256;
    std::vector<LiteralValues *> constantElements;
    std::vector<Value> templateObjects;
    Value templateObject(int site);
    void fillLiteral(Object *, int, std::span<const Value>);
    Value forwardedTarget(const Code &, Object *);
    std::optional<Value> copyFreshTree(Value, Object *function, unsigned &budget);
    std::optional<Value> constructRecord(Value, std::span<const Value>);
    std::optional<Value> tryFieldReader(const Code &code, Value receiver, std::span<const Value> args) {
        if ((code.reader->base < 0 && !receiver.is(Tag::Object)) || hasNativeStackLimit() ||
            frames.size() >= stackProbeDepth || protectedDepth >= int(stackProbeDepth) || heap.due())
            return {};
        checkAgentStop();
        return readFieldPath(code, receiver, args);
    }
    std::optional<Value> tryFieldMethod(const Code &code, Value receiver, std::span<const Value> args) {
        if (!code.leaf) {
            if (code.callPlan && code.callPlan->indexed)
                return readIndexedExpression(*code.callPlan->indexed, args);
            return {};
        }
        const auto &leaf = *code.leaf;
        if ((!leaf.numericField && !leaf.choice && !leaf.fieldProducts && !leaf.fieldStore) ||
            hasNativeStackLimit() || frames.size() >= stackProbeDepth || protectedDepth >= int(stackProbeDepth))
            return {};
        checkAgentStop();
        if (leaf.choice) {
            if (!receiver.is(Tag::Object) || heap.due())
                return {};
            return readFieldChoice(*leaf.choice, receiver, args);
        }
        if (leaf.fieldStore) {
            if (!receiver.is(Tag::Object) || heap.due() || frames.size() + 1 >= stackProbeDepth)
                return {};
            return runFieldStore(leaf, receiver, args);
        }
        if (leaf.fieldProducts)
            return runFieldProducts(leaf, receiver, args);
        return runNumericField(*leaf.numericField, receiver, args);
    }
    std::optional<Value> runFieldProducts(const LeafCode &, Value, std::span<const Value>);
    std::optional<Value> runFieldStore(const LeafCode &, Value, std::span<const Value>);
    bool hasNumberConversion(const IndexedRead &);
    bool sumIndexedCalls(const NumericLoop &, Env *, double first, double end);
    std::optional<Value> readIndexedExpression(const IndexedRead &, std::span<const Value>);
    Value readTypedField(Object &, int key, const WindowSite &);
    std::optional<Value> runNumericField(const NumericFieldExpression &, Value, std::span<const Value>);
    std::optional<Value> runLeafCode(const LeafCode &, Object *, Value, std::span<const Value>);
    template <bool freshTrees, bool terminal = false>
    std::optional<Value> runLeaf(const LeafCode &, Object *, Value, std::span<const Value>,
                                 int &callsLeft, unsigned depth);
    std::optional<Value> readFieldPath(const Code &, Value, std::span<const Value>, unsigned depth = 0);
    std::optional<Value> runObjectLeaf(const Code &, Value, std::span<const Value>, bool);
    Value makeObjectLiteral(int site, std::span<const Value> values);
    Value makeConstantArray(int site);
    void copyProperties(Object *destination, Value source, std::span<const Value> excluded);
    const Value *ordinaryDataField(Object *, int key);
    Value *writableDataField(Object *, int key);
    bool canCacheOrdinaryField(Object *, int key);
    Property *cachedOwn(Object *, int);
    Value getNamed(Value, int, std::optional<Signal> *escape = nullptr);
    bool extendField(Object *, int key, Value);
    std::optional<bool> compareRegisterField(const RegisterInstruction &, Env *, Value);
    bool writeRegisterField(const RegisterInstruction &, Env *, Value);
    void setNamed(Value, int, Value, bool);
    Value hostBuiltin(Native, Value, std::span<const Value>);
    Value createHostExport(HostModule, size_t slot);
    void installHostGlobals();
    Value hostModuleBuiltin(Native, std::span<const Value>);
    Value hostDescriptorBuiltin(Native, std::span<const Value>);
    Value hostTerminalBuiltin(Native, int);
    Value hostFilesystemBuiltin(Native, std::span<const Value>);
    Value hostProcessBuiltin(Native, std::span<const Value>);
    Value hostUrlGet(std::span<const Value>);
    std::string inspect(Value, bool hexadecimal = false);
    void printValues(std::span<const Value>);
    Value hostInspect(Value);
    std::string formatHost(std::span<const Value>);
    Value hostText(std::string_view);
    Value hostOwnedText(std::string &&);
    Value formatHostString(std::span<const Value>);
    Value hostTimerBuiltin(Native, Value, Value);
    Value hostIoBuiltin(Native, Value, Value);
    Value hostSignalBuiltin(Value, Value);
    std::vector<std::byte> writeValueArchive(Value);
    ValueGraph snapshotValue(Value);
    Value restoreValue(ValueGraph);
    Value hostWorkerConstructor();
    Value hostWorkerBuiltin(Native, Value, std::span<const Value>, Object *);
    Object *workerPrototype = nullptr, *workerConstructor = nullptr;
    bool runHostTask();
    void invokeHostCallback(Value, const char *, std::span<const Value> = {});
    void writeOutput(std::string_view);
    Value wrapFile(std::FILE *, FileStream);
    Object *filePrototype = nullptr;
    void installTestAgent(Object *host);
    Value testAgentBuiltin(Native, std::span<const Value>);
    std::unique_ptr<std::mt19937_64> randomEngine;
    std::array<Object *, 12> typedProtos{}, typedConstructors{};
    struct TypedSpeciesCache {
        const Object *prototype = nullptr;
        std::array<uint64_t, 3> revisions{};
        const Property *constructor = nullptr, *species = nullptr;
    } typedSpeciesCache;
    WindowSite fieldLengthSite;
    Object *typedArrayConstructor = nullptr;
    Object *sharedBufferProto = nullptr, *bufferProto = nullptr, *dataViewProto = nullptr;
    uint64_t toIndex(Value);
    Value toBigInt(Value);
    Value parseBigInt(std::u16string_view);
    Value bigIntAsN(Native, Value width, Value value);
    std::optional<Value> bigIntWidthNumber(Value outer, Value inner, Value width, Value input);
    struct BigIntWidthResult {
        uint64_t input = 0;
        unsigned format = 0;
        Value result;
    };
    LookupCache<BigIntWidthResult, 128> bigintWidths;
    Value dataViewBuiltin(Native, Value, std::span<const Value>, bool, Object *newTarget = nullptr);
    Value dataViewAccess(Native, const DataViewState &, std::span<const Value>, bool primitiveOnly);
    Value typedElement(const TypedView &, uint32_t);
    Value typedBigInt(ElementType, uint64_t bits);
    bool setTypedElement(const TypedView &, uint32_t, Value);
    Object *createBuffer(uint64_t, bool shared = false, std::optional<uint64_t> maximum = {});
    Object *adoptBufferStorage(BufferBytes);
    Object *adoptSharedBufferStorage(BufferBytes);
    Object *createBuffer(std::vector<std::byte>);
    Object *createBufferCopy(std::span<const std::byte>);
    void detachBuffer(BufferStorage &);
    Object *createTypedView(Object *backing, ElementType, uint32_t offset, uint32_t length,
                            bool tracksLength = false, Object *prototype = nullptr);
    Value uint8TextBuiltin(Native, Value, std::span<const Value>);
    Value bufferBuiltin(Native, Value, std::span<const Value>, bool, Object *newTarget = nullptr);
    Value typedStatic(Native, Value, std::span<const Value>);
    Value typedMethod(TypedMethod, Value, std::span<const Value>);
    Value joinTypedElements(const TypedView &, uint32_t length, std::u16string_view separator);
    struct ElementCallback;
    std::optional<Value> transformPacked(Native, std::span<const Value>, Value callback, Value result,
                                         bool started);
    bool mapCollectedElements(const TypedView &, Value callback, std::span<const Value>);
    Value typedIteration(TypedMethod, Value, std::span<const Value>, uint32_t length);
    Value primitiveTypedCall(Native, Value receiver, std::span<const Value>);
    Value primitiveTypedSlice(Native, Object *, const TypedView &, std::span<const Value>);
    Value primitiveCall(Value target, Value receiver, std::span<const Value>);
    Value typedCreate(Value ctor, std::span<const Value> args, uint64_t minimum, TypedAccess = TypedAccess::Write);
    bool intrinsicTypedSpecies(Object *, ElementType);
    Value typedSpeciesConstructor(Value source);
    Value typedSpecies(Value source, std::span<const Value> args, uint64_t minimum,
                       TypedAccess = TypedAccess::Write, Value species = Value::empty());
    Object *snapshotTypedBuffer(const TypedView &, uint32_t first, uint32_t count, BufferEdit edit = {});
    Value typedBuiltin(Native, Value, std::span<const Value>, bool, Object *newTarget = nullptr);
    Object *collectionProtos[4]{};
    Object *weakRefProto = nullptr;
    Object *finalizationProto = nullptr;
    void installFinalization(IntrinsicExports &);
    Value finalizationBuiltin(Native, Value, std::span<const Value>, Object *newTarget = nullptr);
    void queueFinalizations(std::span<FinalizationRegistry *const>);
    void cleanupFinalization(Object *);
    std::unordered_set<Cell *> &keptObjects;
    Object *iteratorProto = nullptr, *iteratorBase = nullptr, *iteratorCtor = nullptr;
    std::array<Object *, 3> extraIteratorProtos{};
    Object *iteratorHelperProto = nullptr, *iteratorWrapperProto = nullptr;
    Value iteratorBuiltin(Native, Value, std::span<const Value>, Object *newTarget);
    Value resumeHelper(Object *, bool closing);
    Value returnHelperCompat(HelperState &);
    Value nextOrClose(Value);
    Value flattenableIterator(Value, bool strings);
    void closeDirect(Value, bool suppress = false);
    Value stepDirect(Value source, Value next, bool readValue = true);
    Value makeIteratorZip(Value input, Value options, bool keyed);
    Value resumeIteratorZip(Object *, bool closing);
    void closeZipInputs(std::span<DirectIterator>, bool suppress);
    Value unscopablesSymbol, iteratorSymbol, spreadableSymbol, arrayValuesFunction, hasInstanceSymbol,
        speciesSymbol, tagSymbol, matchSymbol, searchSymbol, replaceSymbol, splitSymbol, matchAllSymbol,
        arrayConstructor;
    std::unordered_map<std::u16string, Value> &registeredSymbols;
    Value bindFunction(Value, std::span<const Value>);
    Value functionText(Value);
    Value functionLocation(Native, Value);
    struct FunctionSourceEntry {
        int function = -1;
        Value text;
    };
    LookupCache<FunctionSourceEntry, 64> functionSources;
    std::string instanceKey, matchKey, searchKey, replaceKey, splitKey, matchAllKey;
    std::optional<bool> fastInstance(Value, Value);
    bool ordinaryInstance(Value, Value);
    Object *iteratorFrom(Value, Value, bool closeOnError = false);
    Object *spreadIterator(Value);
    Object *builtinIterator(Value, int kind = 0);
    Object *iterator(Value);
    Value collectionBuiltin(Native, Value, std::span<const Value>, bool, Object *newTarget = nullptr);
    Value collectionUpsert(Native, Value receiver, Value key, Value value);
    std::pair<Value, bool> speciesArray(Value, uint64_t);
    Value arrayOf(Value, std::span<const Value>);
    Value flattenArray(Native, Value, std::span<const Value>);
    void createElement(Value, uint64_t, Value, bool);
    Value editArray(Native, Value, std::span<const Value>);
    Value iterateArray(Native, Value, std::span<const Value>);
    Value arrayBuiltin(Native, Value, std::span<const Value>);
    std::optional<Value> appendDenseArray(Value, std::span<const Value>);
    Value stringBuiltin(Native, Value, std::span<const Value>);
    static Value stringCharCode(String *, double index);
    static constexpr size_t stackPaddingUnits = 96;
    Value padString(Value source, double requested, Value filler, bool prefix);
    std::optional<Value> dateRoundTrip(Value parse, Value format, Value receiver);
    Value constructNumericDate(double);
    double parseDateValue(Value);
    Value formatDateValue(double, DateFormat);
    Value dateBuiltin(Native, Value, std::span<const Value>, bool, Object *newTarget = nullptr);
    struct NumericComparison { bool ascending; size_t mixedZeros; };
    static std::optional<NumericComparison> numericComparison(std::span<const Value>, const Code &);
    void sortNumbers(std::span<Value>, NumericComparison);
    bool sortPropertyComparison(std::span<Value>, Code::PropertyComparison);
    void sortValues(std::vector<Value> &, Value compare);
    void sortTyped(const TypedView &source, const TypedView &destination, uint32_t length, Value compare);
    Value sortArray(Value, Value, bool);
    Value sortArrayByOrigin(Value, Value, bool, uint64_t length);
    Value rawString(std::span<const Value>);
    Value htmlString(Native, Value, std::span<const Value>);
    Value legacyEscape(Native, Value);
    struct LegacyEscapeResult {
        String *input = nullptr;
        Native method{};
        Value result;
    };
    LookupCache<LegacyEscapeResult, 128> legacyEscapes;
    Value splitString(Value, std::span<const Value>);
    Value splitRegExp(Value, std::span<const Value>);
    Value formatFixed(Value, std::span<const Value>);
    Value formatNumber(Native, Value, std::span<const Value>);
    Value parseNumeric(Native, std::span<const Value>);
    std::shared_ptr<const JsonPrimitiveArray> jsonPrimitiveArray;
    struct JsonArrayCache {
        String *source = nullptr;
        LiteralValues *values = nullptr;
        bool checked = false;
    } jsonArrayCache;
    Value parseJsonValue(String *);
    Value parseJsonText(std::u16string_view);
    Value parseLatinJson(std::string_view);
    Value parseJson(Value source, Value reviver, bool extended);
    Value makeRawJson(Value);
    Value jsonBuiltin(Native, std::span<const Value>);
    Value regexProtocol(Native, Value, std::span<const Value>);
    Value protocolExec(Value rx, Value input);
    Value regexpSpecies(Value);
    Value matchAllString(Value, Value);
    Value matchAllRegExp(Value, Value);
    Value nextRegExpMatch(Value);
    Object *regexpIteratorProto = nullptr;
    Value replaceProtocol(Native, Value, std::span<const Value>);
    Value replaceRegExp(Value rx, Value input, Value replacement);
    Value replaceWithCompiledRegex(Value rx, Value input, Value replacement);
    void appendReplacement(std::u16string &out, std::u16string_view part);
    bool plainReplacementRegExp(Value);
    bool hasStandardRegExpExec() const;
    bool canSkipLiteralReplacement();
    void advanceEmptyMatch(Value rx, Value input, bool unicode);
    bool canSplitNatively(Value receiver, Value separator, Value limit);
    Value splitNativeRegExp(Value source, const Regex &regex, uint32_t limit);
    uint64_t initialRegExpRevision = 0, initialRegExpCtorRevision = 0;
    Property *initialRegExpSplit = nullptr, *initialRegExpConstructor = nullptr;
    Property *initialRegExpExec = nullptr;
    Property *initialRegExpReplace = nullptr;
    bool isRegExp(Value);
    Value stringPattern(Value, bool forceGlobal);
    Object *regexpConstructor = nullptr;
    Value regexObject(std::shared_ptr<const Regex>, Object *proto = nullptr);
    Value regexBuiltin(Native, Value, std::span<const Value>, bool, Object *newTarget = nullptr);
    Value executeRegExp(Value receiver, Value input, bool captureResult);
    void discardRegExpExec(Value, std::span<const Value>);
    bool canSkipDiscardedMethod(Env *, Location, int key);
    bool discardNativeCall(Value target, Value receiver, std::span<const Value> args) {
        if (!target.is(Tag::Object) || target.object()->flavor != Flavor::Native ||
            frames.size() > 256 || protectedDepth > 256 || hasNativeStackLimit())
            return false;
        auto native = Native(target.object()->functionIndex());
        if (native != Native::RegExec)
            return canDiscardNativeResult(native);
        discardRegExpExec(receiver, args);
        return true;
    }
    Env *variableEnvironment(Env *, int functionName = -1) const;
    int evalDeclarationSlot(Env *, int) const;
    void declareEvalBinding(Env *, int, bool function);
    void initializeEvalFunction(Env *, int, Value, bool laterVar);
    struct EvaluationEntry {
        std::string source;
        std::vector<int> layouts;
        int code = -1, origin = 0;
        bool strict = false, reused = false;
        bool matchesScope(const Env *) const;
    };
    LookupCache<EvaluationEntry, 32> evaluations;
    struct DynamicFunctionEntry {
        std::string parameters, body;
        const Env *globalScope = nullptr;
        Native kind = Native::FunctionCtor;
        int code = -1;
        bool reused = false;
    };
    LookupCache<DynamicFunctionEntry, 16> dynamicFunctions;
    int compileEvaluation(std::string_view, Env *, bool strict, int origin);
    Value executeEvaluation(int, Env *);
    Value evaluate(Value, Env *, bool strict, int origin);
    Value createDynamicFunction(Native, std::span<const Value>, Object *newTarget = nullptr);
    Heap &heap;
    std::vector<Value> literals;
    Value programText(std::string_view bytes, std::string *scratch = nullptr);
    Value initializeLiteral(size_t index);
    Value readFunctionMetadata(Object *, std::string_view);
    Value literal(size_t index) {
        auto &cached = literals[index];
        if (cached.is(Tag::Empty)) [[unlikely]]
            cached = initializeLiteral(index);
        return cached;
    }
    std::vector<Frame *> frames;
    struct NativeFrame {
        NativeFrame *caller;
        Object *function;
        size_t scriptDepth;
    };
    NativeFrame *nativeFrame = nullptr;
    std::deque<Frame> frameStorage;
    struct TransientEnvironment {
        std::vector<Value> values;
        Env env;
        Env *bind(Env *parent, int layout, size_t slots) {
            values.resize(slots);
            env.slots = values;
            env.parent = parent;
            env.layout = layout;
            env.retainedByClosure = false;
            return &env;
        }
    };
    std::deque<TransientEnvironment> transientEnvs;
    Env *reuseEnvironment(Env *parent, int layout, size_t slots) {
        const size_t level = frames.size();
        while (transientEnvs.size() <= level)
            transientEnvs.emplace_back();
        return transientEnvs[level].bind(parent, layout, slots);
    }
    std::vector<Value> pins;
    std::unordered_map<int, Value> bigConstants;
    std::unordered_map<std::string, Value> &symbolKeys;
    size_t &symbolCount;
    Value toPrimitiveSymbol;
    Object *bigProto = nullptr, *symbolProto = nullptr, *dateProto = nullptr, *regexpProto = nullptr;
    Value promiseConstructor;
    Object *promisePrototype = nullptr;
    std::deque<PromiseJob> &promiseJobs;
    void enqueueJob(PromiseJob);
    void runPromiseJob(const PromiseJob &);
    bool executeQueuedJob();
    void finishScriptTurn();
    Value promiseBuiltin(Native, Value, std::span<const Value>, bool construct, Env *context,
                         Object *newTarget);
    Value promiseFunction(Native, Env *, int length);
    PromiseCapability resolvingFunctions(Value);
    PromiseCapability newPromiseCapability(Value constructor);
    Value promiseResolve(Value constructor, Value value);
    void resolvePromise(Value promise, Value value);
    void settlePromise(Value promise, Value result, bool reject);
    void queueReaction(const PromiseObject &, const PromiseReaction &);
    void drainPromiseJobs();
    void reportRejections();
    std::map<uint64_t, Value> &pendingRejections;
    uint64_t &nextRejection;
    Value combinePromises(Native, Value constructor, Value iterable);
    Value combinedElement(Native, Env *, Value);
    void finishCombined(Env *, bool reject);
    Object *disposableStackPrototype = nullptr, *asyncDisposableStackPrototype = nullptr;
    Value makeSuppressedError(Value, Value, Value message = {}, Object *prototype = nullptr);
    Value disposalBuiltin(Native, Value, std::span<const Value>, Object *, Env *);
    void installDisposableStacks(IntrinsicExports &);
    void addDisposableResource(DisposableRecords &, Value, bool async);
    void addScopeResource(Value &slot, Value resource, bool async);
    std::optional<Value> disposeScope(Value &slot, Completion &);
    void recordDisposalError(Completion &, Value);
    Value combineDisposalErrors(Value error, Value previous);
    std::optional<Value> advanceDisposal(DisposableRecords &, Value &error);
    void continueAsyncDisposal(Env *);
    Value disposeAsyncIterator(Value);
    Object *baseErrorConstructor = nullptr;
    static constexpr size_t errorKindCount = unsigned(IntrinsicFamily::InternalError) - unsigned(IntrinsicFamily::Error) + 1;
    std::array<Object *, errorKindCount> errorPrototypes{};
    struct CachedErrorStack {
        std::array<std::pair<int, int>, 6> positions;
        size_t depth = 0;
        Value text;
    } lastErrorStack;
    Object *errorPrototype(Native);
    Object *makeErrorObject(Object *prototype);
    void installErrorCause(Object *, Value);
    Value makeError(std::string_view name, std::string_view message, const ErrorLocation * = nullptr);
    Value typeError(std::string_view message, std::optional<Signal> *escape);
    std::string propertyMessage(PropertyFailure, const std::string &key, Value base = {}) const;
    void captureErrorStack(Object *, bool constructed = false, const ErrorLocation * = nullptr);
    void finishIterator(Object *iterator);
    void closeAfterThrow(Object *iterator);
    std::vector<Object *> joining;
    int &protectedDepth;
    void releaseCopiedArguments(size_t level, std::span<const Value> actual);
    struct Tail {
        bool pending = false;
        Value fn, self;
        std::vector<Value> args;
    } tail;
    bool updateCaptured(Object *, const Code &, Value &);
    Value makeArguments(const Code &, Value, Env *, std::span<const Value>);
    Value runWindow(Object *, Value, std::span<const Value>, std::optional<Signal> *escape = nullptr);
    Value callOne(Value, Value, std::span<const Value>, bool, Object *newTarget = nullptr,
                  Machine *constructionCaller = nullptr, std::optional<Signal> *escape = nullptr);
    bool constructible(Value);
#if defined(__GNUC__) || defined(__clang__)
    [[gnu::cold, gnu::noinline]]
#endif
    [[noreturn]] void rejectConstructor(Object *);
    Value constructWithTarget(Value, Object *, std::span<const Value>);
    Value constructParent(Value, Object *, std::span<const Value>);
    Object *prototypeFromConstructor(Object *, Native fallback);
    void createClass(Value, Value, bool, int, Value);
    Value functionNameFromKey(Value, std::string_view prefix = {});
    void installHome(Object *, Value, Value, ClassMemberKind);
    void addClassMember(Value, Value, Value, ClassMemberKind, bool);
    void initializeClass(Value, Value, bool);
    Property *privateProperty(Value, const std::string &);
    Value *loopBinding(Env *, Location, bool write = false);
    bool canSkipOverwrites(const OverwritePlan &, Env *, Value *index, double first, double last);
    struct IndexTransition {
        Shape *from = nullptr, *to = nullptr;
        uint32_t begin = 0, count = 0;
    };
    std::array<IndexTransition, 32> indexTransitions{};
    bool appendIndexedFields(Object *, uint32_t, uint32_t, Value, bool, double);
    bool runStream(const NumericLoop &, Env *, double first, double end);
    bool appendBigIntSequence(const NumericLoop &, Env *, Object *, Value, uint32_t first, uint32_t end);
    bool runBigPolynomial(const NumericLoop &, Env *, uint64_t count);
    bool runGeneratorSum(const EnumerableSum &, Env *, Object *);
    bool runEnumerableSum(const EnumerableSum &, Env *, Value);
    std::string iteratorKeyName;
    struct PatternIteratorCache {
        uint64_t baseRevision = UINT64_MAX, arrayRevision = UINT64_MAX, iteratorRevision = UINT64_MAX, rootRevision = UINT64_MAX;
        Property *factory = nullptr, *next = nullptr;
        bool mayClose = false;
    } patternIterator;
    bool canReadArrayPattern(Object *, bool standardOnly = false);
    bool applyPattern(const BindingPattern &, Env *, Value);
    bool standardArrayIterator(Object *);
    Value integralBigInt(double);
    bool runCollectionLoop(const CollectionLoop &, Env *);
    bool copyIndexedValues(const IndexedLoop &, const double *, Value *const *, int64_t);
    bool runIndexedLoop(const IndexedLoop &, Env *);
    bool runIndexedPresence(const IndexedPresence &, Env *);
    bool runOrderedScan(const OrderedScan &, Env *);
    bool executeRegister(const RegisterInstruction &, Frame &, int &ip, bool constructing,
                         std::optional<Signal> *escape);
    bool runNumericLoop(const NumericLoop &, Env *);
    bool trimArrayLoop(const NumericLoop &, Env *);
    Value runEntryBranches(const EntryBranches &, Value, std::span<const Value>, int &);
    Value execute(int id, Env *env, bool construct = false, Value function = {}, Value receiver = {},
                  int ip = 0, Continuation *state = nullptr, std::optional<Signal> *escape = nullptr);
    Value executeInstructions(int, Env *, bool, Value, Value, int, Continuation *, std::optional<Signal> *);
    Object *generatorProto = nullptr, *asyncGeneratorProto = nullptr;
    Object *generatorFnProto = nullptr, *asyncGeneratorFnProto = nullptr, *asyncFnProto = nullptr;
    Value asyncIteratorSymbol;
    Value runStackFrame(Object *, Value, std::span<const Value>, std::optional<Signal> *escape = nullptr);
    bool siteGet(Value, int, const WindowSite &, Frame &, int, Value &out, std::optional<Signal> *escape = nullptr);
    Value siteGetSlow(Value, int, const WindowSite &, std::optional<Signal> *);
    void configureResumable(Object *, const Code &);
    Value startResumable(Object *, Env *, Value, bool wrapScriptResult = false);
    Value resumeContinuation(Continuation *, ResumeKind, Value);
    Value generatorBuiltin(Native, Value, std::span<const Value>, Env *);
    Value iteratorResult(Value, bool);
    Object *iteratorRecord(Value, bool, bool allowMissing = false);
    DelegateStep advanceDelegate(Continuation *, Value);
    Value recordCall(Object *, ResumeKind, Value, bool);
    void awaitValue(Continuation *, Value, AwaitAction);
    void observePromise(Value, PromiseReaction);
    void pumpAsync(Continuation *);
    void runAsync(Continuation *, ResumeKind, Value);
    void finishRequest(Continuation *, Value, bool, bool);
    Value asyncFromSyncResult(Value, Value, bool);
    void closeAfterRejection(Value);

    void collect();
    GlobalInitializers globalInitializers{};
    Value arrayToString, intrinsicFunctionConstructor;
    Value intrinsicArrayToString();
    Value intrinsicArrayValues();
    void installGenerators();
    void installDate(IntrinsicExports &);
    void installDatePrototype();
    void installRegExp(IntrinsicExports &);
    void installIterators(IntrinsicExports &);
    void installAtomics(IntrinsicExports &);
    void installSetOperations(Object *);
    Value setOperation(Native, Value, Value);
    Value atomicsBuiltin(Native, std::span<const Value>);
    std::vector<AtomicWaiter> &atomicWaiters;
    void queueAtomicWake(Value promise, bool timedOut);
    bool waitForAtomicDeadline(bool block = true,
        std::chrono::steady_clock::time_point until = std::chrono::steady_clock::time_point::max());
    Value disposeSymbol, asyncDisposeSymbol;
    void ensureIterators() {
        if (!iteratorBase) [[unlikely]]
            globalInitializers.load(IntrinsicFamily::Iterators);
    }
    void installStrings(IntrinsicExports &);
    void installNumbers(IntrinsicExports &);
    void installBooleans(IntrinsicExports &);
    void installSymbolAndBigInt(IntrinsicExports &);
    Object *symbolOrBigIntPrototype(Tag tag) {
        if (!symbolProto) [[unlikely]]
            globalInitializers.load(IntrinsicFamily::SymbolAndBigInt);
        return tag == Tag::Symbol ? symbolProto : bigProto;
    }
    Object *primitivePrototype(Tag tag) {
        auto *&proto = tag == Tag::String    ? stringProto
                       : tag == Tag::Boolean ? booleanProto
                                             : numberProto;
        if (!proto) [[unlikely]] {
            auto family = tag == Tag::String    ? IntrinsicFamily::Strings
                          : tag == Tag::Boolean ? IntrinsicFamily::Booleans
                                                : IntrinsicFamily::Numbers;
            globalInitializers.load(family);
        }
        return proto;
    }
    void installPromise(IntrinsicExports &);
    void deferErrors();
    void installError(IntrinsicFamily, IntrinsicExports &);
    Object *nativeFunction(const char *, Native, int);
    Value makeHostFunction(std::string name, int arity, HostCallable *, bool constructor = false);
    Object *intrinsicMethod(Object *, const char *, Native, int arity = 0, const char *display = nullptr);
    Property &deferMethod(Object *, const char *, Native, int arity = 0, bool enumerable = false);
    void deferMethods(Object *, std::span<const MethodDeclaration>);
    void deferGetter(Object *, const char *, Native);
    void getter(Object *, const char *, Native, const char *label = nullptr);
    Object *exportFunction(IntrinsicExports &, const char *, Native, int arity);
    static void linkConstructor(Object *, Object *);
    void deferIntrinsic(Object *, const std::string &, IntrinsicFamily, bool enumerable, bool writable);
    void deferGlobal(const char *, IntrinsicFamily, bool enumerable = false);
    void installNamespace(IntrinsicExports &, IntrinsicFamily);
    void installObjectConstructor(IntrinsicExports &);
    void installArrays(IntrinsicExports &);
    bool hasDeferredArrayProperty(std::string_view);
    void loadIntrinsics(IntrinsicFamily);
    void installBinary(IntrinsicExports &);
    void installDataViews(IntrinsicExports &);
    void installSharedBuffers(IntrinsicExports &);
    void installTypedArray(IntrinsicExports &, ElementType);
    void installTypedArrayBase();
    void installCollections(IntrinsicExports &);
    void installMath(IntrinsicExports &);
    Value extraMath(Native, std::span<const Value>);
    std::optional<Value> fastNumericMath(Native, std::span<const Value>);
    Value uriBuiltin(Native, Value);
    void installReflect(IntrinsicExports &);
    void initialize(std::span<const std::string> arguments, bool testHost);
    std::span<const std::string> initialArguments;
    Value primitiveConstructor(Native, std::span<const Value>, bool construct, Object *newTarget);
    Value weakRefConstructor(Value, bool construct, Object *newTarget);
    Value invokeNative(Native native, Value self, std::span<const Value> args, bool construct,
                       std::optional<Signal> *escape = nullptr);
    bool advance(Object *, Value &);
    bool advanceEnumeration(Object *, Value &);
    uint32_t arrayLength(Value);
    bool setArrayLength(Object *, Value, bool throwOnReject);
    bool resizeArray(Object *, uint32_t);
    Value plainBinary(Operator, Value, Value);
    Value numberBinary(Operator, double, double);
    Value numberBinary(Operator, Value, Value);
    // A monotone sequence of unit steps can re-enter int32 range after
    // starting outside it. Keep its original numeric kind in that case.
    Value steppedNumber(Value previous, double result) const {
        if (program.quickJSCompatibility && !previous.integerOperand())
            return Value::floating(result, heap);
        return Value::number(result, heap);
    }
    Value stepNumber(Value previous, int delta) const {
        return steppedNumber(previous, previous.asNumber() + delta);
    }
    // A dense element or a plain data slot can be read without a call
    // or any observable key conversion. Keep holes on the generic path.
    Value indexedData(Value base, Value key) {
        if (base.is(Tag::Object)) {
            auto *object = base.object();
            if (object->flavor == Flavor::Array && key.plainNumber()) {
                const double index = key.asNumber();
                if (index >= 0 && index < object->elements.size() && index == std::trunc(index))
                    return object->elements[uint32_t(index)];
            } else if (object->flavor == Flavor::Plain && key.is(Tag::String)) {
                if (auto *shape = object->shape()) {
                    const int offset = computedOffset(shape, key.stringCell());
                    if (offset >= 0)
                        return object->elements[offset];
                }
            }
        }
        return Value::empty();
    }
    Value getIndex(Value, Value, std::optional<Signal> *escape = nullptr);
    Value readArrayElementOrUndefined(Value receiver, uint64_t index);
    bool canCreateDenseIndex(const Object *, uint32_t) const;
    bool canAppendDense(Object *) const;
    bool canMoveDense(Object *) const;
    static constexpr uint64_t maxArrayLikeLength = UINT64_C(9007199254740991);
    uint64_t arrayLikeLength(Value);
    Value arrayFrom(Value constructor, std::span<const Value>);
    Value arrayFromAsync(Value constructor, std::span<const Value>);
    void resumeArrayFromAsync(Cell *, Value, bool rejected);
    void setIndex(Value, Value, Value, bool);
    Value own(Object *object, const std::string &key);
    void element(Object *, uint32_t, Value);

  public:
    bool trackRejections = true;
    DispatchStats *stats = nullptr;
    Output output;
    Object *global, *objectProto, *arrayProto, *functionProto,
        *stringProto = nullptr, *numberProto = nullptr, *booleanProto = nullptr;
    Machine(Agent &, Program &, Output, std::span<const std::string>, bool, bool testHost = false);
    ~Machine();
    void includeScript(std::string_view source, std::string_view filename, bool forceStrict);
    void runSource(std::string_view source, std::string_view filename, bool module, bool linkOnly, bool forceStrict,
                   bool drainJobs = true);
    int compileSource(std::string_view source, std::string_view filename, bool module, bool forceStrict);
    void runSourceEntry(int entry, std::string_view filename, bool module, bool linkOnly, bool drainJobs = true);
    void evaluateInteractive(std::string_view source, Output diagnostics, bool forceStrict,
                             bool hexadecimal, bool timing);
    std::vector<std::string> completeInteractive(std::string_view object, std::string_view prefix);
    void run(int entry = 0, bool prelude = false, std::string_view filename = {}, bool drainJobs = true);
    void runModule(std::unique_ptr<ModuleGraph>, int, bool prelude, bool linkOnly);
    MemoryUsage memoryUsage() const;
    void dumpMemory() const;
    std::array<Value, 129> characterStrings{};
    Value sliceString(Value source, size_t first, size_t count, std::u16string_view input = {});
    Value string(std::u16string s) {
        if (s.size() > String::maxLength)
            error("RangeError", "invalid string length");
        if (s.empty() || (s.size() == 1 && s.front() < 128)) {
            auto &slot = characterStrings[s.empty() ? 128 : size_t(s.front())];
            if (slot.is(Tag::Undefined))
                slot = Value::stringReference(heap.makeString(std::move(s)));
            return slot;
        }
        if (s.size() >= 16)
            heap.chargeStorage(s.capacity() * sizeof(char16_t));
        return Value::stringReference(heap.makeString(std::move(s)));
    }
    // A borrowed input needs one copy. Byte views here contain Latin-1,
    // never an undecoded multibyte UTF-8 sequence.
    template <class Char> Value copyString(std::basic_string_view<Char> text) {
        if (text.size() < 2) {
            if constexpr (std::is_same_v<Char, char>)
                return latin1String(std::string(text));
            else
                return string(std::u16string(text));
        }
        if (text.size() > String::maxLength)
            error("RangeError", "invalid string length");
        if (text.size() >= 16)
            heap.chargeStorage(text.size() * sizeof(Char));
        return Value::stringReference(heap.makeString(text));
    }
    Value text(std::string_view s);
    Value latin1String(std::string bytes) {
        if (bytes.size() > String::maxLength)
            error("RangeError", "invalid string length");
        if (bytes.empty() || (bytes.size() == 1 && uint8_t(bytes.front()) < 128))
            return text(bytes);
        if (bytes.size() >= 16)
            heap.chargeStorage(bytes.capacity());
        return Value::stringReference(heap.makeString(std::move(bytes)));
    }
    Value stringValue(Value);
    std::vector<Value> smallNumberStrings;
    struct Parsed {
        String *string = nullptr;
        double number = 0;
    };
    LookupCache<Parsed, 128> parsedStrings{};
    Parsed lastFormattedDate;
    struct UtcDateText {
        int64_t seconds = 0;
        String *string = nullptr;
    };
    LookupCache<UtcDateText, 16> utcDateStrings;
    struct Concatenation {
        String *left = nullptr, *right = nullptr, *result = nullptr;
    };
    LookupCache<Concatenation, 256> concatenations{};
    static constexpr size_t shortStringSweepLimit = 1024;
    std::vector<String *> shortStrings;
    size_t shortStringCount = 0;
    Value shortString(std::u16string_view);
    Value shortLatinString(std::string_view);
    template <class Char> Value internShortString(std::basic_string_view<Char>);
    Value concatenate(Value, Value);
    Value concatenateNumber(Value string, double number, bool suffix);
    Value big(BigInt &&n) {
        if (auto word = n.asInt64())
            return bigWord(*word);
        return heap.makeInteger(std::move(n));
    }
    Value big(const BigInt &n) {
        if (auto word = n.asInt64())
            return bigWord(*word);
        return heap.copyInteger(n);
    }
    Value bigWord(int64_t n) {
        if (Value::canInlineBigInt(n))
            return Value::inlineBigInt(n);
        return Value::wordBigInt(heap.makeIntegerWord(n));
    }
    Value stepBigInt(Value, bool decrement);
    Value symbol(std::u16string s) {
        return Value::reference(Tag::Symbol, heap.makeSymbol(std::move(s), symbolCount++));
    }
    std::string propertyKey(Value);
    Value bigBinary(Operator, Value, Value);
    Value numeric(Value);
    Object *make(Flavor f, Object *proto) {
        return heap.makeObject(f, proto, realmRecord);
    }
    Object *plain(Object *prototype) {
        auto *object = make(Flavor::Plain, prototype);
        object->setShape(&emptyShape);
        return object;
    }
    Value array(std::span<const Value> items = {});
    Value get(Value receiver, const std::string &key);
    Value getFrom(Object *target, const std::string &key, Value receiver);
    void descriptor(Object *, const std::string &, Value);
    Value describe(Object *, const std::string &);
    bool has(Object *, const std::string &);
    bool has(Object *, Value key);
    bool hasOwnProperty(Object *, const std::string &);
    bool hasOwnProperty(Object *, Value key);
    bool hasOrdinaryOwnProperty(Object *, const std::string &);
    void set(Value receiver, const std::string &key, Value value, bool strict = true);
    int eraseFieldRun(Value, int key, const Code &, int next, Env *);
    bool erase(Value receiver, const std::string &, bool strict, int keyId = -1);
    bool eraseIndex(Value receiver, Value key, bool strict);
    std::vector<std::string> keys(Object *, bool enumerableOnly = true, bool includeSymbols = false);
    bool enumerableOwn(Object *, const std::string &);
    Object *toObject(Value);
    Value fromEntries(Value);
    Value groupBy(Value input, Value callback, bool asMap);
    Value objectBuiltin(Native, Value, std::span<const Value>);
    Value defineLegacyAccessor(Native, Value receiver, Value key, Value callback);
    struct PropertyRequest {
        Value enumerable, configurable, value, writable, getter, setter;
    };
    struct ProxyTrap;
    Object *numericProxyTarget(Object *, bool write);
    Value proxyBuiltin(Native, Object *, std::span<const Value>, bool);
    Value proxyCall(Object *, Value, std::span<const Value>, Object *newTarget);
    Value keyValue(const std::string &);
    Value proxyGet(Object *, Value receiver, const std::string *name, int atom = -1,
                   Value input = Value::empty());
    // The trap can forward the same string via target[key] or Reflect.get.
    // Cache only its conversion for the duration of the call, never a slot
    // or a value. Re-check the current layout on every read.
    struct ForwardedKey {
        String *name;
        const std::string &key;
        int atom;
        uint32_t index;
    };
    const ForwardedKey *forwardedKey = nullptr;
    Value readForwardedField(Object *object, Value key) {
        if (!forwardedKey || !key.is(Tag::String) || key.stringCell() != forwardedKey->name)
            return Value::empty();
        if (auto *shape = object->shape()) {
            const auto &name = *forwardedKey;
            const int slot = name.atom >= 0 ? shapedOffset(shape, name.atom) : shape->find(name.key);
            if (slot >= 0)
                return object->elements[slot];
        } else if (object->flavor == Flavor::Array && forwardedKey->index < object->elements.size())
            return object->elements[forwardedKey->index];
        return Value::empty();
    }
    bool proxySet(Object *, const std::string *property, Value, Value, bool throwOnReject,
                  Value input = {});
    void assignProxy(Object *, const std::string *property, Value, Value, bool strict, Value input = {});
    bool proxyHas(Object *, const std::string &);
    bool proxyDelete(Object *, const std::string &);
    std::vector<std::string> proxyKeys(Object *);
    std::optional<Property> proxyOwnDescriptor(Object *, const std::string &);
    bool proxyDefine(Object *, const std::string &, PropertyRequest, bool throwOnReject);
    Object *getPrototype(Object *);
    bool setPrototype(Object *, Object *);
    bool isExtensible(Object *);
    bool preventExtensions(Object *);
    bool isArray(Value);
    bool inheritsFrom(Object *, Object *);
    bool compatibleDescriptor(const Property &, const PropertyRequest &);
    PropertyRequest readDescriptor(Value);
    std::optional<Property> ownDescriptor(Object *, const std::string &);
    bool applyDescriptor(Object *, const std::string &, PropertyRequest, bool throwOnReject = true);
    bool setFrom(Object *, const std::string &, Value, Value receiver, bool throwOnReject = false);
    void defineProperties(Object *, Value);
    Value primitive(Value, std::string_view hint = "default");
    std::u16string toString(Value);
    std::string key(Value);
    double number(Value);
    std::string_view numberFailure(Value) const;
    Value binary(Operator, Value, Value);
    Value unary(Operator, Value);
    Value call(Value fn, Value self, std::span<const Value> args, bool construct = false,
               std::optional<Signal> *escape = nullptr);
#if defined(__GNUC__) || defined(__clang__)
    [[gnu::cold, gnu::noinline]]
#endif
    [[noreturn]] void error(std::string_view name, std::string_view message, const ErrorLocation * = nullptr);
    [[noreturn]] void syntaxError(const SyntaxError &, std::string_view filename = "<input>");
};
} // namespace rockjs
