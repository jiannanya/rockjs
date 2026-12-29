#include "cli/repl.hpp"
#include "cli/memory_limit.hpp"
#include "cli/input_options.hpp"
#include "owned_source.hpp"
#include "platform/file_read.hpp"
#include "platform/transient_memory.hpp"
#include <charconv>
#include <cinttypes>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
namespace {
using rockjs::FileReadResult;

class OptionCursor {
    std::span<char *const> arguments;
    std::string_view group;
    char shortOption[3] = {'-', '\0', '\0'};

  public:
    explicit OptionCursor(std::span<char *const> args) : arguments(args) {}

    std::string_view option() {
        if (group.empty()) {
            if (arguments.empty())
                return {};
            std::string_view first = arguments.front();
            if (first.size() <= 2 || first.front() != '-' || std::string_view("dehimqsIT").find(first[1]) == first.npos)
                return first;
            group = first.substr(1);
            arguments = arguments.subspan(1);
        }
        shortOption[1] = group.front();
        return {shortOption, 2};
    }

    bool grouped() const { return !group.empty(); }
    void advance() {
        if (grouped())
            group.remove_prefix(1);
        else
            arguments = arguments.subspan(1);
    }
    const char *take() {
        if (arguments.empty())
            return nullptr;
        const char *value = arguments.front();
        arguments = arguments.subspan(1);
        return value;
    }
    const char *takeExpression() {
        if (grouped())
            return std::exchange(group, {}).data();
        return take();
    }
    std::span<char *const> remaining() const { return arguments; }
};

void printUsage() {
    std::puts(
        "Usage: rockjs [--std] [--check] [--test262] [--backend=stack|register] [--dispatch-stats] "
        "[--no-unhandled-rejection] [--eager-weak-refs] [--quickjs-compat] [--allow-blocking-atomics] [--module|--script] [--check=resolve] [--preload=FILE] "
        "[--strict] [--legacy-regexp-statics] [-s|--strip-source] [-q|--quit] [-i|--interactive] [-I|--include FILE] "
        "[--memory-limit BYTES] [--stack-size BYTES] [-d|--dump] [-T|--trace] "
        "[-e SCRIPT | --eval SCRIPT | FILE | -] [arguments...]\n"
        "--preload runs a separate script before either a script or a module.");
}
} // namespace
int main(int argc, char **argv) {
    std::string file = "<stdin>";
    std::string_view expressionSource;
    size_t memoryLimit = 0;
    bool eval = false;
    rockjs::RunOptions options;
    options.hostModules = true;
    options.exitProcess = &std::exit;
    rockjs::DispatchStats stats;
    bool check = false, forceScript = false, quit = false, interactive = false;
    std::string preload;
    std::vector<std::string> includes;
    OptionCursor cursor(argc > 0 ? std::span<char *const>(argv + 1, size_t(argc - 1)) : std::span<char *const>{});
    for (auto arg = cursor.option(); !arg.empty(); arg = cursor.option()) {
        if (arg == "-e" || arg == "--eval") {
            cursor.advance();
            const char *expression = cursor.takeExpression();
            if (!expression) {
                std::fputs("rockjs: missing script after -e\n", stderr);
                return 2;
            }
            file = "<cmdline>";
            expressionSource = expression;
            eval = true;
            continue;
        } else if (arg == "-I" || arg == "--include") {
            cursor.advance();
            const char *include = cursor.take();
            if (!include) {
                std::fputs("rockjs: missing filename after --include\n", stderr);
                return 2;
            }
            includes.emplace_back(include);
            continue;
        } else if (arg == "--std")
            options.standardLibrary = true;
        else if (arg == "--legacy-regexp-statics")
            options.legacyRegExpStatics = true;
        else if (arg == "--test262")
            options.test262Host = true;
        else if (arg == "--allow-blocking-atomics")
            options.allowBlockingAtomics = true;
        else if (arg == "--dump" || arg == "-d")
            options.dumpMemory = true;
        else if (arg == "--trace" || arg == "-T")
            options.traceAllocations = true;
        else if (arg == "--check")
            check = true;
        else if (arg == "--strict")
            options.forceStrict = true;
        else if (arg == "-s") {
            options.stripSource = true;
            options.stripDebugInfo = true;
        } else if (arg == "--strip-source") {
            options.stripSource = true;
            options.stripDebugInfo = false;
        } else if (arg == "--quit" || arg == "-q")
            quit = true;
        else if (arg == "--interactive" || arg == "-i")
            interactive = true;
        else if (arg == "--module" || arg == "-m") {
            options.module = true;
            forceScript = false;
        } else if (arg == "--script") {
            options.module = false;
            options.linkOnly = false;
            forceScript = true;
        } else if (arg == "--check=resolve") {
            options.module = true;
            options.linkOnly = true;
        } else if (arg.starts_with("--preload=")) {
            preload = arg.substr(std::string_view("--preload=").size());
        } else if (arg == "--memory-limit" || arg.starts_with("--memory-limit=")) {
            const auto argument = arg.substr(std::string_view("--memory-limit").size());
            cursor.advance();
            const auto *amount = argument.empty() ? cursor.take() : argument.data() + 1;
            if (!amount || !rockjs::parseMemoryLimit(amount, memoryLimit)) {
                std::fputs("rockjs: invalid size after --memory-limit\n", stderr);
                return 1;
            }
            continue;
        } else if (arg == "--stack-size" || arg.starts_with("--stack-size=")) {
            const auto argument = arg.substr(std::string_view("--stack-size").size());
            cursor.advance();
            const auto *amount = argument.empty() ? cursor.take() : argument.data() + 1;
            if (!amount || !rockjs::cli::parseStackSize(amount, options.stackSize)) {
                std::fputs("rockjs: invalid size after --stack-size\n", stderr);
                return 2;
            }
            continue;
        } else if (arg == "--backend=stack")
            options.backend = rockjs::Backend::Stack;
        else if (arg == "--backend=register")
            options.backend = rockjs::Backend::Register;
        else if (arg == "--no-unhandled-rejection")
            options.reportUnhandledRejections = false;
        else if (arg == "--quickjs-compat")
            options.quickJSCompatibility = true;
        else if (arg == "--eager-weak-refs")
            options.eagerWeakRefs = true;
        else if (arg == "--dispatch-stats")
            options.stats = &stats;
        else if (arg == "--version") {
            std::puts("rockjs 0.2.0");
            return 0;
        } else if (arg == "--help" || arg == "-h") {
            printUsage();
            return 0;
        } else if (cursor.grouped()) {
            std::fprintf(stderr, "rockjs: unsupported option %.*s\n", int(arg.size()), arg.data());
            return 2;
        } else {
            break;
        }
        cursor.advance();
    }
    auto positional = cursor.remaining();
    const bool endOfOptions = !positional.empty() && std::string_view(positional.front()) == "--";
    if (endOfOptions)
        positional = positional.subspan(1);
    if (!eval) {
        if (!positional.empty()) {
            file = positional.front();
            positional = positional.subspan(1);
            if (!endOfOptions && file.starts_with('-') && file != "-") {
                std::fprintf(stderr, "rockjs: unsupported option %s\n", file.c_str());
                return 2;
            }
        }
    }
    const bool hasInput = eval || file != "<stdin>";
    options.moduleEntryHasMetadata = !eval && file != "-" && file != "<stdin>";
    if (!hasInput && !check && !quit && rockjs::terminalInput())
        interactive = true;
    bool creatingContext = memoryLimit && (quit || (!check && !options.linkOnly));
    try {
        rockjs::setProcessMemoryLimit(memoryLimit);
        std::pmr::string source(rockjs::transientMemory());
        if (quit) {
            options.module = false;
            options.linkOnly = false;
            rockjs::runOwnedSource(source, file, stdout, {}, options);
            return 0;
        }
        std::vector<std::string> arguments;
        std::span<const std::string> args;
        if (!positional.empty()) {
            arguments.reserve(positional.size() + !eval);
            if (!eval)
                arguments.push_back(file);
            for (const auto *argument : positional)
                arguments.emplace_back(argument);
            args = arguments;
        } else if (!eval) {
            args = std::span(&file, 1);
        }
        std::unique_ptr<rockjs::IncludedScripts> includedScripts;
        // Under a limit the realm must fit before compilation begins.
        if ((memoryLimit || interactive || !includes.empty()) && !check && !options.linkOnly)
            includedScripts = std::make_unique<rockjs::IncludedScripts>(stdout, args, options);
        creatingContext = false;
        if (eval)
            source = expressionSource;
        for (const auto &include : includes) {
            std::pmr::string contents(rockjs::transientMemory());
            if (rockjs::readFileContents(include, contents) != FileReadResult::Complete) {
                std::fprintf(stderr, "rockjs: cannot read include %s\n", include.c_str());
                return 1;
            }
            if (includedScripts)
                includedScripts->include(contents, include);
            else {
                auto script = options;
                script.module = false;
                rockjs::checkWithOptions(contents, include, script);
            }
        }
        if (!eval && (!interactive || hasInput)) {
            FileReadResult status;
            if (file != "<stdin>" && file != "-") {
                status = rockjs::readFileContents(file, source);
            } else {
#ifdef _WIN32
                if (_setmode(_fileno(stdin), _O_BINARY) == -1) {
                    std::fputs("rockjs: cannot read stdin in binary mode\n", stderr);
                    return 1;
                }
#endif
                status = rockjs::readStreamContents(stdin, source) ? FileReadResult::Complete : FileReadResult::CannotRead;
            }
            if (status != FileReadResult::Complete) {
                const auto *problem = status == FileReadResult::CannotOpen ? "open" : "read";
                std::fprintf(stderr, "rockjs: cannot %s %s\n", problem, file.c_str());
                return 1;
            }
        }
        if (!options.module && !forceScript && !eval && file != "-" && file != "<stdin>")
            options.module = std::string_view(file).ends_with(".mjs") || rockjs::cli::startsModule(source, file);
        std::pmr::string preloadSource(rockjs::transientMemory());
        if (!preload.empty()) {
            if (rockjs::readFileContents(preload, preloadSource) != FileReadResult::Complete) {
                std::fprintf(stderr, "rockjs: cannot read preload %s\n", preload.c_str());
                return 1;
            }
            options.preload = preloadSource;
        }
        if (check) {
            rockjs::checkWithOptions(source, file, options);
            return 0;
        }
        if (includedScripts) {
            if (!options.preload.empty())
                includedScripts->include(options.preload, "<preload>");
            includedScripts->run(source, file, options.module, options.linkOnly);
        } else
            rockjs::runOwnedSource(source, file, stdout, args, options);
        if (options.stats)
            std::fprintf(stderr,
                         "dispatch %" PRIu64 " register %" PRIu64 " misses %" PRIu64
                         " indexed_steps %" PRIu64 "\n",
                         stats.instructions, stats.registerInstructions, stats.guardMisses,
                         stats.indexedSteps);
        if (includedScripts) {
            const int status = interactive ? rockjs::runInteractive(*includedScripts, options.quickJSCompatibility) : 0;
            if (options.dumpMemory && status == 0)
                includedScripts->dumpMemory();
            return status;
        }
        return 0;
    } catch (const rockjs::HostExit &exit) {
        return exit.status();
    } catch (const std::bad_alloc &) {
        if (creatingContext) {
            std::fputs("rockjs: cannot allocate JS context\n", stderr);
            return 2;
        }
        std::fputs("InternalError: out of memory\n", stderr);
        return 1;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
