#pragma once
#include "rockjs/engine.hpp"
#include "compiler/bytecode.hpp"
#include "runtime/promise.hpp"
#include "runtime/value.hpp"
#include <compare>
#include <filesystem>
#include <set>
#include <unordered_set>

namespace rockjs {
class Machine;
class ModuleGraph;
enum class ModuleEntry : uint8_t { Imported, Main, Anonymous };

// The command-line loader and the Test262 host have different attribute
// policies. Embedders with a custom loader retain typed module requests.
enum class ModuleAttributes { Standard, QuickJS, QuickJSTest262 };

inline ModuleAttributes moduleAttributes(const Program &program, const ModuleLoader *loader) {
    if (!program.quickJSCompatibility || loader)
        return ModuleAttributes::Standard;
    return program.test262Host ? ModuleAttributes::QuickJSTest262 : ModuleAttributes::QuickJS;
}

inline std::optional<ModuleType> dataModuleType(std::string_view name, ModuleAttributes policy) {
    if (name == "json")
        return ModuleType::Json;
    if (policy != ModuleAttributes::Standard)
        return ModuleType::JavaScript;
    if (name == "text")
        return ModuleType::Text;
    if (name == "bytes")
        return ModuleType::Bytes;
    return {};
}

class ModuleLoadError final : public Error {
  public:
    enum class Kind { Reference, Syntax, Type };
    ModuleLoadError(Kind kind, const std::string &message) : Error(message), kind(kind) {}
    std::string_view name() const noexcept;
  private:
    Kind kind;
};

struct ModuleBinding {
    int module = -1;
    int slot = -1;
    ModulePhase phase = ModulePhase::Evaluation;
    bool operator==(const ModuleBinding &) const = default;
};

struct ModuleNamespace final : Object {
    using Exports = std::vector<std::pair<std::string, ModuleBinding>>;
  private:
    friend class ModuleGraph;
    Exports exports;
    const int module;
    const bool deferred;
    Cell *realm;
  public:
    ModuleGraph &graph;
    ModuleNamespace(ModuleGraph &owner, Cell *record, int id, bool deferred)
        : Object(Flavor::ModuleNamespace, nullptr), module(id), deferred(deferred), realm(record), graph(owner) {
        extensible = false;
    }
    void trace(Marker &) override;
    bool isDeferred() const { return deferred; }
    bool ordinaryKey(const std::string &) const;
    const Exports *linkedExports() const { return deferred ? nullptr : &exports; }
    const Exports &exportKeys(Machine &) const;
    const ModuleBinding *find(Machine &, const std::string &) const;
};

class ModuleGraph {
    friend struct CompiledImageAccess;
    struct DataModule {
        ModuleType type;
        std::string source;
    };
    struct Instance {
        std::vector<int> dependencies;
        std::vector<ModuleBinding> imports;
        std::unique_ptr<DataModule> pendingData;
        bool linked = false;
        ModuleEntry entry = ModuleEntry::Imported;
        bool native = false;
        Env *environment = nullptr;
        ModuleNamespace *nameSpace = nullptr;
        ModuleNamespace *deferredNamespace = nullptr;
        Value meta;
        enum class State { Linked, Evaluating, Awaiting, Evaluated };
        State state = State::Linked;
        int index = -1, ancestor = -1, cycleRoot = -1, asyncOrder = -1;
        unsigned pendingDependencies = 0;
        std::vector<int> asyncParents;
        PromiseCapability completion;
        Value failure = Value::empty();
    };
    struct Resolution {
        ModuleBinding binding;
        bool ambiguous = false;
    };
    Program &program;
    bool allowHostModules;
    ModuleLoader *loader;
    Cell *realm = nullptr;
    std::unordered_map<int, Instance> instances;
    std::unordered_map<std::string, int> locations;
    int nextAsyncOrder = 0;
    struct NativeData { Value initializer, privateValue; };
    std::unique_ptr<std::unordered_map<int, NativeData>> nativeData;
    int nativeModuleId(std::string_view) const;
    NativeData &ensureNativeData(int id);

    int load(std::string identifier, std::optional<std::string_view> source, ModuleType = ModuleType::JavaScript,
             ModulePhase = ModulePhase::Evaluation);
    void instantiateData(Machine &, Instance &);
    int loadRequested(std::string_view referrer, const std::string &request, ModuleType, ModulePhase);
    template <class Load> int loadTransaction(Load &&load);
    Resolution resolve(int, const std::string &, std::set<std::pair<int, std::string>> &) const;
    Resolution resolve(int, const std::string &) const;
    void exportedNames(int, std::unordered_set<int> &, std::set<std::u16string> &) const;
    void evaluate(Machine &, int, std::vector<int> &, int &);
    void gatherAsyncDependencies(int, std::unordered_set<int> &, std::vector<int> &) const;
    bool readyForSyncExecution(int, std::unordered_set<int> &) const;
    bool evaluationComplete(const Instance &) const;
    void startAsync(Machine &, int);
    void ancestors(int, std::vector<int> &);
    void reject(Machine &, int, Value);

  public:
    explicit ModuleGraph(Program &program, bool nativeModules = false, ModuleLoader *loader = nullptr)
        : program(program), allowHostModules(nativeModules), loader(loader) {}
    int loadHostModule(HostModule);
    void registerNativeModule(Machine &, std::string, std::span<const std::pair<std::string, Value>>, Value initializer);
    void setNativeModuleExport(std::string_view, std::string_view, Value);
    void setNativeModulePrivateValue(std::string_view, Value);
    Value getNativeModulePrivateValue(std::string_view) const;
    int loadRoot(std::string_view source, std::string_view path);
    int loadRootFile(const std::filesystem::path &path);
    int loadRelative(Machine &, std::string_view referrer, const std::string &request, ModuleType,
                     ModulePhase = ModulePhase::Evaluation);
    void link(Machine &, int);
    void selectEntry(int, ModuleEntry);
    Value evaluate(Machine &, int);
    void evaluateSync(Machine &, int);
    std::vector<int> asyncDependencies(int) const;
    void completeAsync(Machine &, int, Value, bool rejected);
    Value nameSpace(Machine &, int, ModulePhase phase = ModulePhase::Evaluation);
    Value importMeta(Machine &, int);
    Value read(Machine &, ModuleBinding);
    const ModuleBinding *imported(int, int) const;
    void trace(Marker &) const;
};
} // namespace rockjs
