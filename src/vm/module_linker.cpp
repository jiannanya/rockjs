#include "vm/modules.hpp"
#include "compiler/program_append.hpp"
#include "frontend/lexer.hpp"
#include "platform/file_read.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <climits>
#include <iterator>
#include <tuple>

namespace rockjs {
namespace {
void requireModuleSource(ModulePhase phase, std::string_view name) {
    if (phase == ModulePhase::Source)
        throw ModuleLoadError(ModuleLoadError::Kind::Syntax, std::string(name) + ":1: SyntaxError: no module source");
}
std::string moduleKey(const std::string &name, ModuleType type) {
    auto key = name;
    if (type != ModuleType::JavaScript) {
        key.push_back('\0');
        key.push_back(char(type));
    }
    return key;
}
} // namespace

std::string_view ModuleLoadError::name() const noexcept {
    switch (kind) {
    case Kind::Reference: return "ReferenceError";
    case Kind::Syntax: return "SyntaxError";
    case Kind::Type: return "TypeError";
    }
    return "Error";
}

bool ModuleNamespace::ordinaryKey(const std::string &key) const {
    return (!key.empty() && uint8_t(key.front()) == 255) || (deferred && key == "then");
}
const ModuleNamespace::Exports &ModuleNamespace::exportKeys(Machine &machine) const {
    if (deferred)
        graph.evaluateSync(machine, module);
    return exports;
}
const ModuleBinding *ModuleNamespace::find(Machine &machine, const std::string &key) const {
    if (ordinaryKey(key))
        return nullptr;
    const auto &bindings = exportKeys(machine);
    auto i = std::find_if(bindings.begin(), bindings.end(), [&](const auto &entry) {
        return entry.first == key;
    });
    return i == bindings.end() ? nullptr : &i->second;
}
void ModuleNamespace::trace(Marker &marker) {
    Object::trace(marker);
    marker.mark(realm);
}

template <class Load> int ModuleGraph::loadTransaction(Load &&load) {
    // Loading can fail midway through a cyclic graph. Restore the previous
    // set of module locations and leave any existing module instances valid.
    ProgramAppend append(program);
    size_t keep = program.modules.size();
    try {
        const int id = load();
        append.commit();
        return id;
    } catch (...) {
        std::erase_if(locations, [keep](const auto &entry) { return size_t(entry.second) >= keep; });
        std::erase_if(instances, [keep](const auto &entry) { return size_t(entry.first) >= keep; });
        throw;
    }
}
int ModuleGraph::loadRoot(std::string_view source, std::string_view path) {
    if (path.empty())
        path = "<module>";
    return loadTransaction([&] {
        auto identifier = loader ? std::string(path) : std::filesystem::absolute(path).lexically_normal().string();
        return load(std::move(identifier), source);
    });
}
int ModuleGraph::loadRootFile(const std::filesystem::path &path) {
    return loadTransaction([&] { return load(std::filesystem::absolute(path).lexically_normal().string(), {}); });
}
int ModuleGraph::loadRelative(Machine &machine, std::string_view referrer, const std::string &request,
                              ModuleType type, ModulePhase phase) {
    return loadTransaction([&] {
        auto first = program.modules.size();
        const int id = loadRequested(referrer, request, type, phase);
        // A JSON syntax error is a load failure. Roll back the entire new
        // subgraph, including any modules importing the invalid document.
        // Do not touch previously linked modules or run user code here.
        for (auto i = first; i < program.modules.size(); ++i) {
            auto &instance = instances.at(int(i));
            if (instance.pendingData && instance.pendingData->type == ModuleType::Json)
                instantiateData(machine, instance);
        }
        return id;
    });
}
int ModuleGraph::loadRequested(std::string_view referrer, const std::string &request, ModuleType type,
                               ModulePhase phase) {
    if (allowHostModules) {
        const auto host = hostModuleNamed(request);
        if (host != HostModule::None) {
            requireModuleSource(phase, request);
            if (type != ModuleType::JavaScript)
                throw ModuleLoadError(ModuleLoadError::Kind::Type, "host modules do not support data module types");
            return loadHostModule(host);
        }
    }
    if (auto found = locations.find(request); found != locations.end() && program.modules[found->second].code < 0) {
        requireModuleSource(phase, request);
        if (type != ModuleType::JavaScript)
            throw ModuleLoadError(ModuleLoadError::Kind::Type, "native modules do not support data module types");
        return found->second;
    }
    if (loader) {
        auto identifier = loader->resolve(referrer, request);
        if (!identifier || identifier->empty())
            throw ModuleLoadError(ModuleLoadError::Kind::Reference, "ReferenceError: cannot resolve module '" + request + "'");
        return load(std::move(*identifier), {}, type, phase);
    }
    const auto directory = std::filesystem::absolute(std::filesystem::path(referrer)).parent_path();
    auto name = (directory / request).lexically_normal().string();
    // File imports infer JSON from a lowercase extension. Explicit text
    // and byte imports, host modules and virtual loaders retain their type.
    if (type == ModuleType::JavaScript && name.ends_with(".json") &&
        moduleAttributes(program, loader) != ModuleAttributes::QuickJSTest262)
        type = ModuleType::Json;
    return load(std::move(name), {}, type, phase);
}
int ModuleGraph::loadHostModule(HostModule kind) {
    const char *name = hostModuleName(kind);
    auto key = std::string(1, '\0') + name;
    if (auto found = locations.find(key); found != locations.end())
        return found->second;
    const int id = int(program.modules.size());
    CompiledModule record;
    record.file = name;
    record.code = -1;
    record.host = kind;
    for (const auto &entry : hostModuleExports(kind))
        record.exports.push_back({ExportDeclaration::Kind::Local, entry.name, -1, int(record.exports.size()), {}});
    program.modules.push_back(std::move(record));
    locations.emplace(std::move(key), id);
    instances.try_emplace(id);
    return id;
}
void ModuleGraph::registerNativeModule(Machine &machine, std::string name,
                                       std::span<const std::pair<std::string, Value>> exports, Value initializer) {
    if (name.empty() || name.find('\0') != name.npos)
        throw Error("invalid native module specifier");
    if (locations.contains(name) || (allowHostModules && hostModuleNamed(name) != HostModule::None))
        throw Error("module already registered: " + name);
    if (exports.size() > size_t(INT_MAX))
        throw Error("too many native module exports");

    CompiledModule record;
    record.file = name;
    record.code = -1;
    record.exports.reserve(exports.size());
    std::unordered_set<std::string_view> distinctNames;
    distinctNames.reserve(exports.size());
    for (const auto &entry : exports) {
        const auto &key = entry.first;
        if (!distinctNames.insert(key).second)
            throw Error("duplicate native module export: " + key);
        record.exports.push_back({ExportDeclaration::Kind::Local, key, -1, int(record.exports.size()), {}});
    }
    loadTransaction([&] {
        const int id = int(program.modules.size());
        auto *environment = machine.heap.makeEnvironment(nullptr, -1, exports.size());
        for (size_t slot = 0; slot < exports.size(); ++slot)
            environment->slots[slot] = exports[slot].second;
        program.modules.push_back(std::move(record));
        locations.emplace(std::move(name), id);
        auto &instance = instances.try_emplace(id).first->second;
        instance.environment = environment;
        instance.native = true;
        if (!initializer.is(Tag::Undefined))
            ensureNativeData(id).initializer = initializer;
        return id;
    });
}
int ModuleGraph::nativeModuleId(std::string_view name) const {
    const auto location = locations.find(std::string(name));
    if (location == locations.end() || !instances.at(location->second).native)
        throw Error("unknown native module");
    return location->second;
}
ModuleGraph::NativeData &ModuleGraph::ensureNativeData(int id) {
    if (!nativeData)
        nativeData = std::make_unique<std::unordered_map<int, NativeData>>();
    return (*nativeData)[id];
}
void ModuleGraph::setNativeModulePrivateValue(std::string_view name, Value value) {
    ensureNativeData(nativeModuleId(name)).privateValue = value;
}
Value ModuleGraph::getNativeModulePrivateValue(std::string_view name) const {
    const auto id = nativeModuleId(name);
    if (nativeData) {
        const auto data = nativeData->find(id);
        if (data != nativeData->end())
            return data->second.privateValue;
    }
    return {};
}
void ModuleGraph::setNativeModuleExport(std::string_view module, std::string_view name, Value value) {
    const auto id = nativeModuleId(module);
    auto &instance = instances.at(id);
    const auto &exports = program.modules[id].exports;
    const auto target = std::find_if(exports.begin(), exports.end(), [&](const auto &entry) {
        return entry.name == name;
    });
    if (target == exports.end())
        throw Error("unknown native module export");
    instance.environment->slots[target->local] = value;
}
int ModuleGraph::load(std::string name, std::optional<std::string_view> input, ModuleType type, ModulePhase phase) {
    if (name.find('\0') != name.npos)
        throw ModuleLoadError(ModuleLoadError::Kind::Reference, "ReferenceError: invalid module identifier");
    if (type != ModuleType::JavaScript) {
        if (auto found = locations.find(name); found != locations.end() && program.modules[found->second].code < 0)
            throw ModuleLoadError(ModuleLoadError::Kind::Type, "native modules do not support data module types");
    }
    auto key = moduleKey(name, type);
    // QuickJS caches file imports by path. Reuse the first type without
    // adding aliases to the typed cache used by custom module loaders.
    if (program.quickJSCompatibility && !loader && !input &&
        (type == ModuleType::JavaScript || type == ModuleType::Json)) {
        const auto alternate = type == ModuleType::Json ? ModuleType::JavaScript : ModuleType::Json;
        if (auto it = locations.find(moduleKey(name, alternate)); it != locations.end()) {
            requireModuleSource(phase, name);
            return it->second;
        }
    }
    if (auto it = locations.find(key); it != locations.end()) {
        requireModuleSource(phase, name);
        return it->second;
    }
    const bool provided = input.has_value();
    std::string contents;
    if (!input) {
        if (loader) {
            auto loaded = loader->load(name, type);
            if (!loaded)
                throw ModuleLoadError(ModuleLoadError::Kind::Reference,
                                      name + ":1: ReferenceError: cannot load module");
            contents = std::move(*loaded);
        } else {
            const auto status = readFileContents(std::filesystem::path(name), contents);
            if (status == FileReadResult::CannotOpen)
                throw ModuleLoadError(ModuleLoadError::Kind::Reference,
                                      name + ":1: ReferenceError: cannot open module");
            if (status == FileReadResult::CannotRead)
                throw ModuleLoadError(ModuleLoadError::Kind::Reference,
                                      name + ":1: ReferenceError: cannot read module");
        }
        input = contents;
    }
    requireModuleSource(phase, name);
    int module = int(program.modules.size());
    std::unique_ptr<DataModule> pendingData;
    if (type == ModuleType::JavaScript) {
        try {
            module = compileModule(program, *input, name);
        } catch (const MemoryLimitExceeded &) {
            throw;
        } catch (const Error &failure) {
            throw ModuleLoadError(ModuleLoadError::Kind::Syntax, failure.what());
        }
    } else {
        auto &record = program.modules.emplace_back();
        record.file = name;
        record.code = -1;
        pendingData = std::make_unique<DataModule>(type, provided ? std::string(*input) : std::move(contents));
        record.exports.push_back({ExportDeclaration::Kind::Local, "default", -1, 0, {}});
    }
    locations.emplace(std::move(key), module);
    auto &instance = instances.try_emplace(module).first->second;
    instance.pendingData = std::move(pendingData);
    auto &record = program.modules[module];
    const auto policy = moduleAttributes(program, loader);
    // QuickJS validates the complete list before it attempts to load the
    // first dependency. This affects which error wins for malformed graphs.
    if (policy == ModuleAttributes::QuickJS) {
        for (const auto &request : record.requests)
            for (const auto &[key, value] : request.attributes)
                if (key != "type")
                    throw ModuleLoadError(ModuleLoadError::Kind::Type,
                                          name + ":1: TypeError: unsupported import attribute '" + key + "'");
    }
    for (const auto &request : record.requests) {
        std::optional<ModuleType> requestedType = ModuleType::JavaScript;
        for (const auto &[key, value] : request.attributes) {
            if (key == "type")
                requestedType = dataModuleType(value, policy);
            else if (policy == ModuleAttributes::Standard)
                throw ModuleLoadError(ModuleLoadError::Kind::Syntax,
                                      name + ":1: SyntaxError: unsupported import attribute '" + key + "'");
        }
        if (!requestedType)
            throw ModuleLoadError(ModuleLoadError::Kind::Type,
                                  name + ":1: TypeError: unsupported module type");
        instance.dependencies.push_back(loadRequested(name, request.specifier, *requestedType, request.phase));
    }
    return module;
}
ModuleGraph::Resolution ModuleGraph::resolve(int module, const std::string &name,
                                             std::set<std::pair<int, std::string>> &visited) const {
    using Kind = ExportDeclaration::Kind;
    if (!visited.emplace(module, name).second)
        return {};
    const auto &record = program.modules[module];
    const auto &instance = instances.at(module);
    for (const auto &e : record.exports) {
        if (e.kind == Kind::Star || e.name != name)
            continue;
        if (e.kind == Kind::Namespace)
            return {{instance.dependencies[e.request], -1}};
        if (e.kind == Kind::Indirect)
            return resolve(instance.dependencies[e.request], e.imported, visited);
        for (const auto &binding : record.imports)
            if (e.local == binding.slot) {
                int from = instance.dependencies[binding.request];
                return binding.namespaceImport ? Resolution{{from, -1, record.requests[binding.request].phase}}
                                              : resolve(from, binding.imported, visited);
            }
        return {{module, e.local}};
    }
    if (name == "default")
        return {};
    Resolution result{};
    for (const auto &e : record.exports) {
        if (e.kind != Kind::Star)
            continue;
        auto candidate = resolve(instance.dependencies[e.request], name, visited);
        if (candidate.ambiguous)
            return candidate;
        if (candidate.binding.module < 0)
            continue;
        if (result.binding.module >= 0 && result.binding != candidate.binding)
            return {{}, true};
        result = candidate;
    }
    return result;
}
ModuleGraph::Resolution ModuleGraph::resolve(int module, const std::string &name) const {
    std::set<std::pair<int, std::string>> visited;
    return resolve(module, name, visited);
}
void ModuleGraph::exportedNames(int module, std::unordered_set<int> &visited,
                                std::set<std::u16string> &names) const {
    using Kind = ExportDeclaration::Kind;
    if (!visited.insert(module).second)
        return;
    for (const auto &e : program.modules[module].exports) {
        if (e.kind == Kind::Star)
            exportedNames(instances.at(module).dependencies[e.request], visited, names);
        else if (e.name != "default")
            names.insert(utf16(e.name));
    }
}

void ModuleGraph::instantiateData(Machine &machine, Instance &item) {
    const auto &data = *item.pendingData;
    auto *env = machine.heap.makeEnvironment(nullptr, -1, 1);
    if (data.type == ModuleType::Json) {
        env->slots[0] = machine.parseJsonText(utf16(data.source));
    } else if (data.type == ModuleType::Text) {
        env->slots[0] = machine.hostText(data.source);
    } else {
        machine.globalInitializers.load(IntrinsicFamily::TypedU8);
        const auto bytes = std::as_bytes(std::span(data.source.data(), data.source.size()));
        auto *buffer = machine.createBufferCopy(bytes);
        payload<BufferObject>(buffer).makeImmutable();
        env->slots[0] = obj(machine.createTypedView(buffer, ElementType::U8, 0, buffer->length));
    }
    item.environment = env;
    item.pendingData.reset();
}

void ModuleGraph::link(Machine &machine, int root) {
    realm = machine.realmRecord;
    using Kind = ExportDeclaration::Kind;
    std::vector<int> reachable;
    std::unordered_set<int> visited;
    auto visit = [&](auto &self, int id) -> void {
        if (instances.at(id).linked || !visited.insert(id).second)
            return;
        for (int dependency : instances.at(id).dependencies)
            self(self, dependency);
        reachable.push_back(id);
    };
    visit(visit, root);
    for (int id : reachable) {
        auto &item = instances.at(id);
        if (item.environment)
            continue;
        const auto &record = program.modules[id];
        if (record.code < 0) {
            if (item.pendingData)
                instantiateData(machine, item);
            else
                item.environment = machine.heap.makeEnvironment(nullptr, -1, record.exports.size());
            continue;
        }
        const auto &code = program.functions[record.code];
        auto *env = machine.heap.makeEnvironment(nullptr, code.layout, program.layouts[code.layout].bindingCount());
        env->varScope = true;
        env->slots[code.thisSlot] = {};
        for (int slot : code.varSlots)
            env->slots[slot] = {};
        for (const auto &decl : record.hoisted)
            env->slots[decl.slot] = machine.closure(decl.code, env);
        item.environment = env;
    }
    for (int id : reachable) {
        auto &item = instances.at(id);
        const auto &record = program.modules[id];
        item.imports.clear();
        for (const auto &e : record.exports)
            if (e.kind == Kind::Indirect) {
                auto target = resolve(int(id), e.name);
                if (target.ambiguous || target.binding.module < 0)
                    machine.error("SyntaxError", "cannot resolve export '" + e.name + "'");
            }
        for (const auto &entry : record.imports) {
            const int dependency = item.dependencies[entry.request];
            if (entry.namespaceImport)
                item.environment->slots[entry.slot] = nameSpace(machine, dependency, record.requests[entry.request].phase);
            else {
                auto target = resolve(dependency, entry.imported);
                if (target.ambiguous || target.binding.module < 0)
                    machine.error("SyntaxError", "cannot resolve import '" + entry.imported + "'");
                if (size_t(entry.slot) >= item.imports.size())
                    item.imports.resize(entry.slot + 1);
                item.imports[entry.slot] = target.binding;
            }
        }
        item.linked = true;
    }
}
const ModuleBinding *ModuleGraph::imported(int module, int slot) const {
    const auto &imports = instances.at(module).imports;
    return size_t(slot) < imports.size() && imports[slot].module >= 0 ? &imports[slot] : nullptr;
}
Value ModuleGraph::read(Machine &machine, ModuleBinding binding) {
    if (binding.slot < 0)
        return nameSpace(machine, binding.module, binding.phase);
    auto &result = instances.at(binding.module).environment->slots[binding.slot];
    if (result.is(Tag::Empty)) {
        const auto host = program.modules[binding.module].host;
        if (host == HostModule::None)
            machine.error("ReferenceError", "module binding is uninitialized");
        result = static_cast<RealmRecord *>(realm)->machine.createHostExport(host, binding.slot);
    }
    return result;
}
Value ModuleGraph::nameSpace(Machine &machine, int id, ModulePhase phase) {
    auto &item = instances.at(id);
    const bool deferred = phase == ModulePhase::Deferred;
    auto *&space = deferred ? item.deferredNamespace : item.nameSpace;
    if (space)
        return obj(space);
    auto *created = machine.heap.make<ModuleNamespace>(*this, realm, id, deferred);
    const auto &record = program.modules[id];
    if (record.host != HostModule::None) {
        created->exports.reserve(record.exports.size());
        for (const auto &entry : record.exports)
            created->exports.emplace_back(entry.name, ModuleBinding{id, entry.local});
        // Native export names are ASCII and already distinct.
        std::sort(created->exports.begin(), created->exports.end(),
                  [](const auto &left, const auto &right) { return left.first < right.first; });
    } else {
        std::unordered_set<int> visited;
        std::set<std::u16string> names;
        exportedNames(id, visited, names);
        auto def = resolve(id, "default");
        if (def.binding.module >= 0)
            names.insert(u"default");
        for (const auto &name : names) {
            auto key = utf8(name);
            auto target = resolve(id, key);
            if (!target.ambiguous && target.binding.module >= 0)
                created->exports.emplace_back(std::move(key), target.binding);
        }
    }
    created->define(machine.propertyKey(machine.tagSymbol), machine.text(deferred ? "Deferred Module" : "Module"),
                  false, false, false);
    space = created;
    return obj(space);
}
void ModuleGraph::selectEntry(int id, ModuleEntry entry) {
    auto &item = instances.at(id);
    if (item.state == Instance::State::Linked && item.meta.is(Tag::Undefined))
        item.entry = entry;
}

Value ModuleGraph::importMeta(Machine &machine, int id) {
    auto &item = instances.at(id);
    if (!item.meta.is(Tag::Undefined))
        return item.meta;
    auto *meta = machine.plain(nullptr);
    if (item.entry != ModuleEntry::Anonymous) {
        const auto &identifier = program.modules[id].file;
        if (loader) {
            meta->define("url", machine.text(identifier));
        } else {
            std::error_code error;
            const auto canonical = std::filesystem::canonical(identifier, error);
            meta->define("url", machine.text("file://" + (error ? identifier : canonical.string())));
        }
        meta->define("main", Value::boolean(item.entry == ModuleEntry::Main));
    }
    item.meta = obj(meta);
    return item.meta;
}
void ModuleGraph::trace(Marker &marker) const {
    if (nativeData) {
        for (const auto &[id, data] : *nativeData) {
            marker.mark(data.initializer);
            marker.mark(data.privateValue);
        }
    }
    for (const auto &[id, item] : instances) {
        marker.mark(item.environment);
        marker.mark(item.nameSpace);
        marker.mark(item.deferredNamespace);
        marker.mark(item.meta);
        marker.mark(item.failure);
        marker.mark(item.completion.promise);
        marker.mark(item.completion.resolve);
        marker.mark(item.completion.reject);
    }
}
} // namespace rockjs
