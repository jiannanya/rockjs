#include "bundle/image.hpp"
#include "bundle/program.hpp"
#include "rockjs/embedded.h"
#include "cli/input_options.hpp"
#include "platform/file_read.hpp"
#include "runtime/host_workers.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include "vm/modules.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <limits>

namespace rockjs {
struct CompiledImageAccess {
    static void attach(Machine &vm, std::unique_ptr<ModuleGraph> graph) {
        vm.modules = std::move(graph);
    }

    static void transfer(bundle::Archive &a, ModuleGraph &graph) {
        // Store location aliases in a deterministic order. Only an uninstantiated
        // graph is eligible: environments, promises and live exports are created
        // by the linker in the destination realm.
        const size_t modules = graph.program.modules.size();
        std::vector<std::pair<std::string, int>> locations;
        if (!a.reading()) {
            locations.assign(graph.locations.begin(), graph.locations.end());
            std::sort(locations.begin(), locations.end());
        }
        a(locations);
        for (auto &[key, module] : locations) {
            if (module < 0 || size_t(module) >= modules)
                throw Error("invalid module identifier in image");
            if (a.reading() && !graph.locations.emplace(std::move(key), module).second)
                throw Error("duplicate module identifier in image");
        }
        for (size_t index = 0; index < modules; ++index) {
            auto &entry = a.reading() ? graph.instances[int(index)] : graph.instances.at(int(index));
            if (entry.linked || entry.native)
                throw Error("cannot archive an instantiated module");
            bool data = bool(entry.pendingData);
            a(entry.dependencies, data);
            if (entry.dependencies.size() != graph.program.modules[index].requests.size())
                throw Error("invalid module dependencies in image");
            for (const int dependency : entry.dependencies)
                if (dependency < 0 || size_t(dependency) >= modules)
                    throw Error("invalid module dependency in image");
            if (data) {
                if (a.reading())
                    entry.pendingData = std::make_unique<ModuleGraph::DataModule>();
                a(entry.pendingData->type, entry.pendingData->source);
            }
        }
    }
};

namespace bundle {
namespace {
// The rockjs prefix, program image tag and format version precede the feature flags.
constexpr std::array<uint8_t, 7> signature{'r', 'o', 'c', 'k', 'j', 's', 'P'};
// Version 1 exhausted its flag byte. Emit the two-byte feature set only
// for programs with a plan that an earlier interpreter would misread.
constexpr uint8_t recordSumFlag = 1, queueLoopFlag = 2;
constexpr uint8_t supportedExtensions = recordSumFlag | queueLoopFlag;
constexpr uint8_t bigEndianFlag = 1, quickJSFlag = 2, indexedConverterFlag = 4, viewBatchFlag = 8,
                  viewReadFlag = 16, orderedLoopFlag = 32, bindingWriteFlag = 64, gatherSumFlag = 128;
constexpr uint8_t supportedFlags = bigEndianFlag | quickJSFlag | indexedConverterFlag | viewBatchFlag |
                                   viewReadFlag | orderedLoopFlag | bindingWriteFlag | gatherSumFlag;
using Entries = std::vector<std::pair<bool, int>>;

// Detect incomplete copies and accidental damage to generated C arrays.
uint32_t checksum(std::span<const uint8_t> bytes) {
    uint32_t result = 2166136261U;
    for (auto byte : bytes)
        result = (result ^ byte) * 16777619U;
    return result;
}
void transfer(Archive &a, Options &options, Entries &entries, Program &program, ModuleGraph &graph) {
    a(options.backend, options.standardLibrary, options.stackSize, entries);
    if (a.reading())
        program.useRegisters = options.backend == Backend::Register;
    programTables(a, program);
    CompiledImageAccess::transfer(a, graph);
    a.finish();
    if (entries.empty())
        throw Error("missing entry point in program image");
    for (auto [module, entry] : entries) {
        size_t size = module ? program.modules.size() : program.functions.size();
        if (entry < 0 || size_t(entry) >= size)
            throw Error("invalid entry point in program image");
    }
}
class EmbeddedModules final : public WorkerModules {
    std::span<const uint8_t> payload;
    bool bigEndian;
  public:
    EmbeddedModules(std::span<const uint8_t> data, bool swap) : payload(data), bigEndian(swap) {}
    void restore(Program &program, ModuleGraph &graph) const override {
        Options options;
        Entries ignored;
        Archive reader(payload, bigEndian);
        transfer(reader, options, ignored, program, graph);
    }
};
void execute(std::span<const uint8_t> bytes, std::span<const std::string> args) {
    if (bytes.size() < signature.size() + 6 ||
        !std::equal(signature.begin(), signature.end(), bytes.begin()))
        throw Error("incompatible rockjs program image");
    const auto version = bytes[signature.size()];
    const auto flags = bytes[signature.size() + 1];
    const auto headerSize = signature.size() + 1 + version;
    if ((version != 1 && version != 2) || bytes.size() < headerSize + 4 || (flags & ~supportedFlags) ||
        (version == 2 && (bytes[headerSize - 1] & ~supportedExtensions)))
        throw Error("incompatible rockjs program image");
    const bool bigEndian = flags & bigEndianFlag;
    auto payload = bytes.first(bytes.size() - 4);
    auto stored = bytes.last(4);
    const uint32_t actual = checksum(payload);
    for (size_t i = 0; i < 4; ++i)
        if (stored[i] != uint8_t(actual >> (8 * (bigEndian ? 3 - i : i))))
            throw Error("damaged rockjs program image");
    Options options;
    Entries entries;
    Program program;
    program.quickJSCompatibility = flags & quickJSFlag;
    auto graph = std::make_unique<ModuleGraph>(program, true);
    Archive reader(payload.subspan(headerSize), bigEndian);
    transfer(reader, options, entries, program, *graph);
    // The agent joins any worker threads before the image goes out of scope.
    EmbeddedModules workers(payload.subspan(headerSize), bigEndian);
    Agent agent;
    agent.workerModules = &workers;
    agent.allowHostModules = true;
    agent.quickJSCompatibility = program.quickJSCompatibility;
    agent.eagerWeakRefs = program.quickJSCompatibility;
    agent.moduleEntry = ModuleEntry::Main;
    agent.setStackLimit(options.stackSize);
    Output output{stdout, [](void *file, std::string_view text) {
        std::fwrite(text.data(), 1, text.size(), static_cast<std::FILE *>(file));
    }};
    Machine vm(agent, program, output, args, options.standardLibrary);
    CompiledImageAccess::attach(vm, std::move(graph));
    if (entries.size() == 1 && !entries.front().first) {
        vm.run(entries.front().second);
        return;
    }
    for (size_t i = 0; i < entries.size(); ++i) {
        auto [module, entry] = entries[i];
        const auto &path = module ? program.modules[entry].file
                                  : program.sourceFile(program.functions[entry].origin);
        vm.runSourceEntry(entry, path, module, false, i + 1 == entries.size());
    }
}
} // namespace

std::vector<uint8_t> compile(std::span<const Source> files, Options options) {
    Program program;
    // Lowering and mutable inline caches belong to the destination VM.
    program.useRegisters = false;
    program.quickJSCompatibility = options.quickJSCompatibility;
    program.keepSource = options.keepSource;
    program.keepSourceLocations = options.keepLocations;
    ModuleGraph graph(program, true);
    Entries entries;
    for (const auto &file : files) {
        if (program.file.empty() && !file.dependency)
            program.file = file.path;
        if (file.module || file.dependency) {
            auto id = graph.loadRootFile(file.path);
            if (!file.dependency)
                entries.emplace_back(true, id);
        } else {
            std::string script;
            if (readFileContents(std::filesystem::path(file.path), script) != FileReadResult::Complete)
                throw Error("cannot read " + file.path);
            if (file.detectModule && cli::startsModule(script, file.path))
                entries.emplace_back(true, graph.loadRoot(script, file.path));
            else
                entries.emplace_back(false, appendScript(program, script, file.path, false));
        }
    }
    if (!options.outputFile.empty() && std::filesystem::exists(options.outputFile))
        for (const auto &module : program.modules)
            if (module.host == HostModule::None && std::filesystem::equivalent(module.file, options.outputFile))
                throw Error("the output would overwrite a module dependency");
    std::vector<uint8_t> bytes(signature.begin(), signature.end());
    // Typed stores that call a converter require the converter guard.
    const bool converts = std::ranges::any_of(program.indexedLoops, [](const auto &plan) {
        return std::ranges::any_of(plan.regs, [](auto &r) { return r.role == IndexedLoop::Role::Converter; });
    });
    const bool viewStores = std::ranges::any_of(program.indexedLoops, [](const auto &plan) {
        return plan.batch && plan.batch->writesView();
    });
    const bool viewReads = std::ranges::any_of(program.indexedLoops, [](const auto &plan) {
        return plan.batch && plan.batch->readsView();
    });
    // Mark loops that require the interpreter to preserve operand order.
    const bool orderedLoops = std::ranges::any_of(program.indexedLoops, [](const auto &plan) {
        return std::ranges::any_of(plan.steps, [](const auto &step) {
            return step.op == IndexedLoop::Op::PlusProduct || step.op == IndexedLoop::Op::TimesSum;
        });
    });
    const bool bindingWrites = options.quickJSCompatibility &&
        std::ranges::any_of(program.functions, [](const Code &function) {
            return std::ranges::any_of(function.instructions, [](const Instruction &ins) {
                return (ins.op == Op::ResolveBinding && ins.b == int(BindingResolution::WithWrite)) ||
                       (ins.op == Op::UpdateBinding && ins.b);
            });
        });
    // Older interpreters treat an unknown stream as a store. Reject only
    // images that actually contain a cyclic gather on those runtimes.
    const bool gatherSums = std::ranges::any_of(program.numericLoops, [](const auto &plan) {
        return plan.stream == NumericLoop::Stream::GatherSum;
    });
    const bool recordSums =
        std::ranges::any_of(program.enumerableSums, [](const auto &plan) { return bool(plan.record); });
    const bool queueLoops = std::ranges::any_of(program.numericLoops, [](const auto &plan) {
        using Stream = NumericLoop::Stream;
        return plan.stream == Stream::Rotate ||
               ((plan.stream == Stream::TrimFront || plan.stream == Stream::TrimBack) &&
                plan.value >= 0);
    });
    const uint8_t extensions = (recordSums ? recordSumFlag : 0) | (queueLoops ? queueLoopFlag : 0);
    bytes.push_back(extensions ? 2 : 1);
    bytes.push_back((options.bigEndian ? bigEndianFlag : 0) |
                    (options.quickJSCompatibility ? quickJSFlag : 0) |
                    (converts ? indexedConverterFlag : 0) | (viewStores ? viewBatchFlag : 0) |
                    (viewReads ? viewReadFlag : 0) | (orderedLoops ? orderedLoopFlag : 0) |
                    (bindingWrites ? bindingWriteFlag : 0) | (gatherSums ? gatherSumFlag : 0));
    if (extensions)
        bytes.push_back(extensions);
    Archive writer(bytes, options.bigEndian);
    transfer(writer, options, entries, program, graph);
    auto hash = checksum(bytes);
    for (unsigned i = 0; i < 32; i += 8)
        bytes.push_back(uint8_t(hash >> (options.bigEndian ? 24 - i : i)));
    return bytes;
}
} // namespace bundle
} // namespace rockjs

extern "C" int rockjs_run_embedded(const uint8_t *program, size_t length, int argc, char **argv) {
    try {
        if (!program || argc < 0 || (argc && !argv))
            throw rockjs::Error("invalid program arguments");
        std::vector<std::string> args;
        for (int i = 0; i < argc; ++i) {
            if (!argv[i])
                throw rockjs::Error("invalid program argument");
            args.emplace_back(argv[i]);
        }
        rockjs::bundle::execute({program, length}, args);
        return 0;
    } catch (const rockjs::HostExit &request) {
        return request.status();
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
    } catch (...) {
        std::fputs("rockjs: failed to execute compiled program\n", stderr);
    }
    return 1;
}
