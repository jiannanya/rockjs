#pragma once
#include "rockjs/memory_usage.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>
namespace rockjs {
class Error : public std::runtime_error {
    using std::runtime_error::runtime_error;
};
// std.exit ends script evaluation. The embedding application chooses how to handle the status.
class HostExit final : public Error {
    int status_;

  public:
    explicit HostExit(int status) : Error("script requested host exit"), status_(status) {}
    int status() const noexcept { return status_; }
};
class HostInterrupt final : public Error {
  public:
    HostInterrupt() : Error("script interrupted") {}
};
// The embedding budget was exhausted. This is a host error, not a JS throw.
class MemoryLimitExceeded final : public Error {
  public:
    MemoryLimitExceeded() : Error("JavaScript memory limit exceeded") {}
};
enum class Backend { Stack, Register };
enum class ModuleType { JavaScript, Json, Text, Bytes };
enum class JsonSyntax { Standard, Extended };
enum class StringEncoding { Utf8, Cesu8 };
enum class ValueArchiveFormat { Rockjs, QuickJSBinaryJsonV5 };
class ModuleLoader {
  public:
    virtual ~ModuleLoader() = default;
    // Return a stable identifier, or nullopt if the request cannot be resolved.
    virtual std::optional<std::string> resolve(std::string_view referrer, std::string_view specifier) = 0;
    // A loaded module record is cached by identifier and type in its realm.
    virtual std::optional<std::string> load(std::string_view identifier, ModuleType) = 0;
};
struct DispatchStats {
    std::uint64_t instructions = 0, registerInstructions = 0, guardMisses = 0, indexedSteps = 0;
};
struct RunOptions {
    Backend backend = Backend::Register;
    bool standardLibrary = false;
    DispatchStats *stats = nullptr;
    bool reportUnhandledRejections = true;
    bool test262Host = false;
    bool module = false;
    bool linkOnly = false;
    std::string_view preload;
    bool allowBlockingAtomics = false;
    bool hostModules = false;
    // Optional handler for std.exit. A handler that returns is followed by HostExit.
    void (*exitProcess)(int) = nullptr;
    bool forceStrict = false;
    bool stripSource = false;
    bool stripDebugInfo = false;
    std::size_t stackSize = 0;
    bool dumpMemory = false;
    ModuleLoader *moduleLoader = nullptr;
    // Provide import.meta.url and import.meta.main for directly executed modules.
    bool moduleEntryHasMetadata = true;
    // The host keeps this flag alive while the context uses it. Other threads
    // may request interruption. Clearing the flag permits later evaluations.
    const std::atomic<bool> *interruptFlag = nullptr;
    // Let the embedding application run queued jobs after each script or value operation.
    // The synchronous runModule entry point always waits for module evaluation.
    bool drainJobs = true;
    // Report object and arena allocations to the execution output stream.
    bool traceAllocations = false;
    // Some hosts expect weak targets to disappear before the current job
    // ends. Opt in to collection at unprotected WeakRef observation points.
    bool eagerWeakRefs = false;
    // Opt in to the additional web legacy RegExp constructor properties.
    bool legacyRegExpStatics = false;
    // Use QuickJS-style WeakRef lifetime and intrinsic property descriptors.
    bool quickJSCompatibility = false;
    // Managed allocation budget in bytes, shared by this execution's realms
    // and Workers. Zero means unlimited. This is not a process RSS limit.
    std::size_t memoryLimit = 0;
    // Approximate allocated bytes between collections. Zero uses adaptive GC.
    std::size_t gcThreshold = 0;
    // Optional upstream for engine PMR storage. Keep it alive until teardown
    // and use a thread-safe resource when enabling Workers.
    std::pmr::memory_resource *memoryResource = nullptr;
};
// Persistent execution in one realm. Calls use the owning thread and the host
// keeps the output stream and optional statistics and module loader alive.
class Context final {
    struct State;
    std::shared_ptr<State> state;

  public:
    // Values retain their JavaScript objects while their owning context is open.
    // Use a handle on the same thread as its context.
    class ValueHandle {
        friend class Context;
        friend struct State;
        struct Root;
        std::shared_ptr<Root> root;
        explicit ValueHandle(std::shared_ptr<Root>);
        const Root &checked() const;
        std::shared_ptr<Root> requireOwner(const std::shared_ptr<State> &) const;

      public:
        enum class Kind { Undefined, Null, Boolean, Number, String, BigInt, Symbol, Object };
        Kind kind() const;
        bool asBoolean() const;
        double asNumber() const;
        std::u16string asString() const;
        std::string asBigIntString() const;
        std::optional<std::u16string> symbolDescription() const;
    };
    // Value-returning execution and property operations preserve the thrown
    // JavaScript value for the caller, including objects, symbols and undefined.
    class ScriptException final : public Error {
        friend class Context;
        friend struct State;
        ValueHandle thrown;
        int line;
        ScriptException(std::string message, ValueHandle thrown, int line);

      public:
        const ValueHandle &value() const noexcept { return thrown; }
    };
    using NativeCallback = std::function<ValueHandle(const ValueHandle &receiver, std::span<const ValueHandle> arguments)>;
    using NativeDataCallback = std::function<ValueHandle(const ValueHandle &receiver,
                                                         std::span<const ValueHandle> arguments,
                                                         std::span<const ValueHandle> data)>;
    enum class PromiseState { Pending, Fulfilled, Rejected };
    struct PromiseStatus {
        PromiseState state;
        ValueHandle result;
    };
    struct PromiseCapability {
        ValueHandle promise, resolve, reject;
    };
    using PromiseRejectionTracker =
        std::function<void(const ValueHandle &promise, const ValueHandle &reason, bool handled)>;
    struct ModuleExport {
        std::u16string_view name;
        ValueHandle value;
    };
    enum class PropertyKeyKind { All, String, Symbol };
    struct RecordField {
        std::string_view name;
        // monostate represents undefined. Keys and string values use UTF-8.
        std::variant<std::monostate, std::nullptr_t, bool, double, std::string> value;
    };
    using RecordVisitor = std::function<void(std::span<RecordField>)>;
    struct PropertyDescriptor {
        struct Data {
            ValueHandle value;
            bool writable;
        };
        struct Accessor {
            ValueHandle getter, setter;
        };
        bool enumerable, configurable;
        std::variant<Data, Accessor> property;
    };

    class Realm {
        friend class Context;
        friend struct State;
        ValueHandle global;
        explicit Realm(ValueHandle);
    };
    class CompiledCode {
        friend class Context;
        std::weak_ptr<State> owner;
        std::string filename;
        int entry;
        bool module;
        std::optional<Realm> realm;
        CompiledCode(const std::shared_ptr<State> &, std::string_view, int, bool, std::optional<Realm> = {});
    };
    enum class HostObjectPrototype { Object, Null };
    class HostObjectType {
        friend class Context;
        std::weak_ptr<State> owner;
        std::uint32_t id;
        HostObjectType(const std::shared_ptr<State> &, std::uint32_t);
        std::uint32_t requireOwner(const std::shared_ptr<State> &) const;
    };
    explicit Context(std::ostream &output, const RunOptions &options = {},
                     std::span<const std::string> arguments = {});
    ~Context();
    Context(const Context &) = delete;
    Context &operator=(const Context &) = delete;
    void run(std::string_view source, std::string_view filename = "<script>");
    void runModule(std::string_view source, std::string_view filename);
    CompiledCode compile(std::string_view source, std::string_view filename = "<script>");
    CompiledCode compileModule(std::string_view source, std::string_view filename);
    CompiledCode compileModule(const Realm &, std::string_view source, std::string_view filename);
    // Register fixed exports in this context before importing the module by specifier.
    void registerNativeModule(std::string_view specifier, std::span<const ModuleExport> exports);
    void registerNativeModule(const Realm &, std::string_view specifier, std::span<const ModuleExport> exports);
    // Run a callable once when a native module is first evaluated. It may update the exports.
    void registerNativeModule(std::string_view specifier, std::span<const ModuleExport> exports,
                              const ValueHandle &initializer);
    void registerNativeModule(const Realm &, std::string_view specifier, std::span<const ModuleExport> exports,
                              const ValueHandle &initializer);
    // Update an existing export on a registered native module. All importers see the new value.
    void setNativeModuleExport(std::string_view specifier, std::u16string_view name, const ValueHandle &value);
    void setNativeModuleExport(const Realm &, std::string_view specifier, std::u16string_view name,
                               const ValueHandle &value);
    // Associate a host value with a registered native module in its realm.
    void setNativeModulePrivateValue(std::string_view specifier, const ValueHandle &value);
    void setNativeModulePrivateValue(const Realm &, std::string_view specifier, const ValueHandle &value);
    ValueHandle getNativeModulePrivateValue(std::string_view specifier);
    ValueHandle getNativeModulePrivateValue(const Realm &, std::string_view specifier);
    void run(const CompiledCode &code);
    // Reentrant requests from a host callback run at the next root-safe collection point.
    void collectGarbage();
    // Snapshot managed heap storage and program counts on the owning thread.
    // The snapshot includes allocations awaiting garbage collection.
    MemoryUsage memoryUsage() const;
    // Between evaluations only. A nonzero limit below current usage is rejected.
    void setMemoryLimit(std::size_t bytes);
    void setGCThreshold(std::size_t bytes);
    // Set the script stack budget between evaluations. Zero uses the default platform guard.
    void setStackSize(std::size_t bytes);
    bool hasPendingJobs() const;
    // Queue a callable and its arguments after the jobs already waiting.
    void enqueueJob(const ValueHandle &function, std::span<const ValueHandle> arguments = {});
    // Execute one queued engine job and report whether a job ran.
    bool executePendingJob();
    void checkUnhandledRejections();
    // Observe unhandled rejections and the first reaction added after rejection.
    // Invoked synchronously. An empty callback removes the tracker.
    // The callback may retain handles and inspect promise state. Its exceptions are ignored.
    void setPromiseRejectionTracker(PromiseRejectionTracker);
    // Read a native Promise's state and result without invoking JavaScript.
    // A pending Promise has an undefined result. Other values return nullopt.
    std::optional<PromiseStatus> promiseStatus(const ValueHandle &promise) const;
    // Create a native promise and the functions that settle it. Call resolve
    // or reject with the result when the host operation completes.
    PromiseCapability makePromiseCapability();
    ValueHandle globalObject();
    // Create an independent global environment that shares this Context's
    // heap and job queue. An open Realm handle keeps its global object alive.
    Realm makeRealm();
    ValueHandle globalObject(const Realm &realm);
    ValueHandle evaluateScript(std::string_view source, std::string_view filename = "<script>");
    ValueHandle evaluateScript(const Realm &realm, std::string_view source, std::string_view filename = "<script>");
    ValueHandle evaluateScriptWithThis(const ValueHandle &receiver, std::string_view source,
                                       std::string_view filename = "<script>");
    ValueHandle evaluateScriptWithThis(const Realm &realm, const ValueHandle &receiver, std::string_view source,
                                       std::string_view filename = "<script>");
    // Return the module's completion promise. A host can advance it one job at a time.
    ValueHandle evaluateModule(const CompiledCode &module);
    // Resolve a specifier against the supplied referrer and return the import Promise.
    ValueHandle importModule(std::string_view referrer, std::string_view specifier);
    ValueHandle importModule(const Realm &, std::string_view referrer, std::string_view specifier);
    // Inspect the module without evaluating it or draining queued jobs.
    // Namespace exports reflect their live bindings, including uninitialized bindings.
    void linkModule(const CompiledCode &module);
    ValueHandle getModuleNamespace(const CompiledCode &module);
    ValueHandle getModuleImportMeta(const CompiledCode &module);
    std::string moduleName(const CompiledCode &module) const;
    // Visit the enumerable string fields of a dense array of flat records.
    // Unsupported layouts (including proxies, holes and accessors) return
    // false without running script or invoking the visitor. The visitor may
    // move out string values. Spans and names are valid only for the call.
    // Do not re-enter this Context from the visitor. Exceptions propagate.
    bool visitDataRecords(const ValueHandle &array, const RecordVisitor &visitor);
    ValueHandle getProperty(const ValueHandle &base, std::u16string_view name);
    void setProperty(const ValueHandle &base, std::u16string_view name, const ValueHandle &value);
    ValueHandle getPropertyByKey(const ValueHandle &base, const ValueHandle &key);
    void setPropertyByKey(const ValueHandle &base, const ValueHandle &key, const ValueHandle &value);
    // Access an integer-named property using the exact decimal key, including
    // signed indices beyond the range of exactly representable Numbers.
    ValueHandle getPropertyAtIndex(const ValueHandle &base, std::int64_t index);
    void setPropertyAtIndex(const ValueHandle &base, std::int64_t index, const ValueHandle &value);
    // Observe proxy descriptor traps and preserve live handles for values and accessors.
    // The receiver must be an object. An absent own property returns nullopt.
    std::optional<PropertyDescriptor> getOwnPropertyDescriptor(const ValueHandle &base, std::u16string_view name);
    std::optional<PropertyDescriptor> getOwnPropertyDescriptorByKey(const ValueHandle &base, const ValueHandle &key);
    // Enumerate an object's own keys in JavaScript order, including proxy results.
    std::vector<ValueHandle> ownPropertyKeys(const ValueHandle &object,
                                             PropertyKeyKind kind = PropertyKeyKind::All,
                                             bool enumerableOnly = false);
    // Read a JavaScript descriptor object and apply it to an object receiver.
    // Rejected definitions return false, or throw ScriptException when requested.
    bool defineProperty(const ValueHandle &base, std::u16string_view name, const ValueHandle &descriptor,
                        bool throwOnFailure = false);
    bool definePropertyByKey(const ValueHandle &base, const ValueHandle &key, const ValueHandle &descriptor,
                             bool throwOnFailure = false);
    // Apply a complete native descriptor. Accessors must be callable or undefined.
    // A proxy can observe the definition just as it can for defineProperty.
    bool defineOwnProperty(const ValueHandle &base, std::u16string_view name, const PropertyDescriptor &descriptor,
                           bool throwOnFailure = false);
    bool defineOwnPropertyByKey(const ValueHandle &base, const ValueHandle &key, const PropertyDescriptor &descriptor,
                                bool throwOnFailure = false);
    // Existence checks include inherited properties. Primitive receivers return false.
    bool hasProperty(const ValueHandle &base, std::u16string_view name);
    bool hasPropertyByKey(const ValueHandle &base, const ValueHandle &key);
    // Rejected deletions return false, or throw ScriptException when requested.
    bool deleteProperty(const ValueHandle &base, std::u16string_view name, bool throwOnFailure = false);
    bool deletePropertyByKey(const ValueHandle &base, const ValueHandle &key, bool throwOnFailure = false);
    // Observe proxy extensibility traps. Primitive values return false.
    bool isExtensible(const ValueHandle &value);
    // On success, further properties cannot be added. A rejected request returns false.
    bool preventExtensions(const ValueHandle &value);
    // Prototype operations observe proxy traps. Null and undefined have no prototype.
    ValueHandle getPrototype(const ValueHandle &value);
    // Throws ScriptException if the assignment is rejected.
    void setPrototype(const ValueHandle &value, const ValueHandle &prototype);
    // These comparisons never coerce values or invoke user code.
    bool strictEqual(const ValueHandle &left, const ValueHandle &right) const;
    bool sameValue(const ValueHandle &left, const ValueHandle &right) const;
    bool sameValueZero(const ValueHandle &left, const ValueHandle &right) const;
    // Test truthiness without invoking script.
    bool toBoolean(const ValueHandle &value) const;
    // Convert by JavaScript's abstract operations. Coercion may invoke script
    // and propagate its thrown value as a ScriptException.
    double toNumber(const ValueHandle &value);
    // Truncate and wrap at the requested integer width.
    std::int32_t toInt32(const ValueHandle &value);
    std::uint32_t toUint32(const ValueHandle &value);
    std::int64_t toInt64(const ValueHandle &value, bool allowBigInt = false);
    std::int64_t toBigInt64(const ValueHandle &value);
    // Apply ToIndex for an integer in [0, 2^53 - 1].
    std::uint64_t toIndex(const ValueHandle &value);
    ValueHandle toString(const ValueHandle &value);
    // Return encoded bytes, including any embedded NUL bytes and isolated surrogates.
    std::string toUtf8(const ValueHandle &value, StringEncoding encoding = StringEncoding::Utf8);
    ValueHandle toPropertyKey(const ValueHandle &value);
    // Follows proxy targets without invoking traps. Revocation raises ScriptException.
    bool isArray(const ValueHandle &value) const;
    // Checks the Error brand without invoking script or unwrapping proxies.
    bool isError(const ValueHandle &value) const;
    // Evaluate instanceof, including Symbol.hasInstance and proxy traps.
    bool isInstanceOf(const ValueHandle &value, const ValueHandle &constructor);
    // Inspect call and construct capabilities without invoking script.
    bool isCallable(const ValueHandle &value) const;
    bool isConstructor(const ValueHandle &value) const;
    ValueHandle call(const ValueHandle &function, std::span<const ValueHandle> arguments = {},
                     const ValueHandle *receiver = nullptr);
    ValueHandle construct(const ValueHandle &function, std::span<const ValueHandle> arguments = {},
                          const ValueHandle *newTarget = nullptr);
    // Callback handles belong to this Context. JavaScript jobs drain when the
    // outermost evaluation returns, even when the callback invokes JavaScript.
    ValueHandle makeFunction(std::u16string_view name, int arity, NativeCallback callback);
    // The function traces its data as JavaScript references.
    ValueHandle makeFunction(std::u16string_view name, int arity, std::span<const ValueHandle> data,
                             NativeDataCallback callback);
    // The callback receives new.target in place of the receiver and returns an object.
    ValueHandle makeConstructor(std::u16string_view name, int arity, NativeCallback callback);
    [[noreturn]] void throwValue(const ValueHandle &value);
    ValueHandle makeUndefined();
    ValueHandle makeNull();
    ValueHandle makeObject();
    // Every item is an element, including a single numeric argument.
    ValueHandle makeArray(std::span<const ValueHandle> items = {});
    ValueHandle makeObject(const ValueHandle &prototype);
    HostObjectType registerHostObjectType();
    HostObjectType registerHostObjectType(HostObjectPrototype defaultPrototype);
    // A registered type has separate prototype values in each realm.
    ValueHandle hostObjectPrototype(const HostObjectType &) const;
    ValueHandle hostObjectPrototype(const Realm &, const HostObjectType &) const;
    void setHostObjectPrototype(const HostObjectType &, const ValueHandle &);
    void setHostObjectPrototype(const Realm &, const HostObjectType &, const ValueHandle &);
    // The JavaScript object keeps one share of the opaque data for its lifetime.
    // Limit custom deleters to releasing native resources.
    ValueHandle makeHostObject(const HostObjectType &, std::shared_ptr<void> data,
                               const ValueHandle *prototype = nullptr);
    ValueHandle makeHostObject(const Realm &, const HostObjectType &, std::shared_ptr<void> data,
                               const ValueHandle *prototype = nullptr);
    std::optional<std::shared_ptr<void>> hostObjectData(const HostObjectType &, const ValueHandle &) const;
    // These values are traced as edges of the JavaScript object.
    void setHostObjectReferences(const HostObjectType &, const ValueHandle &, std::span<const ValueHandle>);
    ValueHandle hostObjectReference(const HostObjectType &, const ValueHandle &, std::size_t index) const;
    ValueHandle makeBoolean(bool value);
    ValueHandle makeNumber(double value);
    // Apply JavaScript's TimeClip to milliseconds since the Unix epoch.
    ValueHandle makeDate(double epochMilliseconds);
    ValueHandle makeString(std::u16string_view value);
    // Decode bytes while preserving UTF-8 encodings of UTF-16 surrogate code units.
    ValueHandle makeUtf8String(std::string_view value);
    ValueHandle makeBigInt(std::u16string_view value);
    // Construct exact integers across the full signed and unsigned 64-bit ranges.
    ValueHandle makeBigInt64(std::int64_t value);
    ValueHandle makeBigUint64(std::uint64_t value);
    ValueHandle makeSymbol(std::optional<std::u16string_view> description = {});
    // An rvalue transfers the vector's storage into a fixed-length ArrayBuffer.
    ValueHandle makeArrayBuffer(std::vector<std::byte> bytes = {});
    using ArrayBufferStorage = std::unique_ptr<std::byte[], void (*)(std::byte *) noexcept>;
    // Transfer the region into a fixed-length ArrayBuffer. The deleter releases the
    // storage on the owning thread.
    ValueHandle adoptArrayBuffer(ArrayBufferStorage bytes, std::size_t byteLength);
    // Allocate a zero-filled ArrayBuffer. Providing a maximum permits resizing.
    ValueHandle allocateArrayBuffer(std::size_t byteLength, std::optional<std::size_t> maxByteLength = {});
    // Transfer storage to a fixed-length SharedArrayBuffer. The deleter can run
    // on the thread that releases the last shared reference.
    ValueHandle adoptSharedArrayBuffer(ArrayBufferStorage bytes, std::size_t byteLength);
    // Allocate a zero-filled SharedArrayBuffer. Providing a maximum permits growth.
    ValueHandle allocateSharedArrayBuffer(std::size_t byteLength, std::optional<std::size_t> maxByteLength = {});
    enum class TypedArrayKind {
        Int8, Uint8, Uint8Clamped, Int16, Uint16, Int32, Uint32, Float16, Float32, Float64, BigInt64, BigUint64
    };
    // Use the intrinsic constructor with its ordinary JavaScript arguments.
    ValueHandle makeTypedArray(TypedArrayKind kind, std::span<const ValueHandle> arguments = {});
    struct TypedArrayBuffer {
        ValueHandle buffer;
        std::size_t byteOffset, byteLength, bytesPerElement;
        // Creation-time metadata, as exposed by JS_GetTypedArrayBuffer. Never
        // use it as an access bound after the buffer has changed size.
        std::size_t initialByteLength;
    };
    // Read the internal view slots without invoking JavaScript getters. The
    // handle keeps the backing buffer alive. byteLength is the current usable length.
    TypedArrayBuffer typedArrayBuffer(const ValueHandle &view) const;
    // Detach an ordinary mutable ArrayBuffer and invalidate its views.
    void detachArrayBuffer(const ValueHandle &buffer);
    // Borrow an ordinary buffer on this context's owning thread. Keep the buffer
    // handle alive. Resizing, detaching or transferring ends the borrow.
    std::span<const std::byte> viewArrayBuffer(const ValueHandle &buffer) const;
    std::span<std::byte> editArrayBuffer(const ValueHandle &buffer);
    std::vector<std::byte> copyArrayBuffer(const ValueHandle &buffer);
    void writeArrayBuffer(const ValueHandle &buffer, std::size_t offset, std::span<const std::byte> bytes);
    // Values use the rockjs archive format. Cycles and shared object references survive a round trip.
    std::vector<std::byte> serializeValue(const ValueHandle &value);
    ValueHandle deserializeValue(std::span<const std::byte> bytes);
    // Parse UTF-8 JSON and retain the decoded value.
    ValueHandle parseJson(std::string_view input, std::string_view filename = "<json>",
                          JsonSyntax syntax = JsonSyntax::Standard);
    // Apply JSON serialization semantics, including replacer and toJSON callbacks.
    ValueHandle stringifyJson(const ValueHandle &value, const ValueHandle *replacer = nullptr,
                              const ValueHandle *space = nullptr);
    // The Binary JSON overloads exchange data values with QuickJS 2026-06-04.
    std::vector<std::byte> serializeValue(const ValueHandle &value, ValueArchiveFormat format);
    ValueHandle deserializeValue(std::span<const std::byte> bytes, ValueArchiveFormat format);
};
void runWithOptions(std::string_view source, std::string_view filename, std::ostream &output,
                    std::span<const std::string> arguments, const RunOptions &options);
// A fresh realm for each invocation. The host owns both the source and output stream.
void check(std::string_view source, std::string_view filename);
void check(std::string_view source, std::string_view filename, Backend backend);
void check(std::string_view source, std::string_view filename, Backend backend, bool forceStrict);
void checkModule(std::string_view source, std::string_view filename);
// Parse and compile one source with the same grammar as runWithOptions.
// Does not link dependencies, run preload scripts or execute JavaScript.
void checkWithOptions(std::string_view source, std::string_view filename, const RunOptions &options);
void run(std::string_view source, std::string_view filename, std::ostream &output,
         std::span<const std::string> arguments = {}, bool standardLibrary = false);
} // namespace rockjs
