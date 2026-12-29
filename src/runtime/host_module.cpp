#include "rockjs/engine.hpp"
#include "frontend/lexer.hpp"
#include "platform/file_read.hpp"
#include "runtime/host_module.hpp"
#include "runtime/host_path.hpp"
#include "runtime/host_text.hpp"
#include "runtime/object_payload.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#if defined(__APPLE__)
#include <crt_externs.h>
#elif !defined(_WIN32)
extern char **environ;
#endif
#include <sys/stat.h>
#ifndef _WIN32
#include <signal.h>
#include <sys/wait.h>
#endif

namespace rockjs {
namespace {
using N = Native;

constexpr HostExport stdExports[] = {
    {"__printObject", N::StdInspect, 1},
    {"Error", HostExportKind::ErrorCodes}, {"SEEK_CUR", HostExportKind::Number, SEEK_CUR},
    {"SEEK_END", HostExportKind::Number, SEEK_END}, {"SEEK_SET", HostExportKind::Number, SEEK_SET},
    {"evalScript", N::StdEvalScript, 1}, {"gc", N::StdCollect, 0},
    {"fdopen", N::FileFdOpen, 2}, {"tmpfile", N::FileTmp, 0},
    {"in", HostExportKind::Stream, 0}, {"out", HostExportKind::Stream, 1}, {"err", HostExportKind::Stream, 2},
    {"getenv", N::StdGetEnv, 1}, {"loadFile", N::StdLoadFile, 1},
    {"loadScript", N::StdLoadScript, 1}, {"open", N::FileOpen, 2},
    {"getenviron", N::StdGetEnvironment, 1}, {"puts", N::StdPuts, 1},
    {"parseExtJSON", N::StdParseExtJson, 1},
    {"printf", N::StdPrintf, 1}, {"sprintf", N::StdSprintf, 1},
#ifndef _WIN32
    {"urlGet", N::StdUrlGet, 1},
#endif
    {"setenv", N::StdSetEnv, 1}, {"strerror", N::StdStrError, 1},
    {"unsetenv", N::StdUnsetEnv, 1}, {"exit", N::StdExit, 1}, {"popen", N::FilePipeOpen, 2},
};
constexpr HostExport binaryJsonExports[] = {
    {"read", HostExportKind::BinaryJsonFunction, 0, 4},
    {"write", HostExportKind::BinaryJsonFunction, 1, 2},
};
constexpr HostExport osExports[] = {
    {"O_RDONLY", HostExportKind::Number, O_RDONLY}, {"O_WRONLY", HostExportKind::Number, O_WRONLY},
    {"O_RDWR", HostExportKind::Number, O_RDWR}, {"O_APPEND", HostExportKind::Number, O_APPEND},
    {"O_CREAT", HostExportKind::Number, O_CREAT}, {"O_EXCL", HostExportKind::Number, O_EXCL},
    {"O_TRUNC", HostExportKind::Number, O_TRUNC},
#ifdef _WIN32
    {"O_TEXT", HostExportKind::Number, _O_TEXT},
    {"S_IFMT", HostExportKind::Number, _S_IFMT}, {"S_IFCHR", HostExportKind::Number, _S_IFCHR},
    {"S_IFDIR", HostExportKind::Number, _S_IFDIR}, {"S_IFREG", HostExportKind::Number, _S_IFREG},
#else
    {"S_IFMT", HostExportKind::Number, S_IFMT}, {"S_IFBLK", HostExportKind::Number, S_IFBLK},
    {"S_IFCHR", HostExportKind::Number, S_IFCHR}, {"S_IFDIR", HostExportKind::Number, S_IFDIR},
    {"S_IFIFO", HostExportKind::Number, S_IFIFO}, {"S_IFLNK", HostExportKind::Number, S_IFLNK},
    {"S_IFREG", HostExportKind::Number, S_IFREG}, {"S_IFSOCK", HostExportKind::Number, S_IFSOCK},
    {"S_ISGID", HostExportKind::Number, S_ISGID}, {"S_ISUID", HostExportKind::Number, S_ISUID},
#endif
    {"chdir", N::OsChdir, 0}, {"getcwd", N::OsGetCwd, 0}, {"mkdir", N::OsMkdir, 1},
    {"now", N::Clock, 0}, {"platform", HostExportKind::Platform}, {"readdir", N::OsReadDir, 1},
    {"realpath", N::OsRealPath, 1}, {"remove", N::OsRemove, 1}, {"rename", N::OsRename, 2},
    {"setTimeout", N::OsSetTimeout, 2}, {"clearTimeout", N::OsClearTimeout, 1},
    {"sleep", N::OsSleep, 1}, {"sleepAsync", N::OsSleepAsync, 1},
    {"open", N::OsOpen, 2}, {"close", N::OsClose, 1}, {"seek", N::OsSeek, 3},
    {"read", N::OsRead, 4}, {"write", N::OsWrite, 4}, {"isatty", N::OsIsTty, 1},
    {"dup", N::OsDup, 1}, {"dup2", N::OsDup2, 2}, {"pipe", N::OsPipe, 0}, {"getpid", N::OsGetPid, 0},
    {"stat", N::OsStat, 1}, {"lstat", N::OsLstat, 1}, {"symlink", N::OsSymlink, 2},
    {"readlink", N::OsReadlink, 1}, {"utimes", N::OsUtimes, 3},
#ifndef _WIN32
    {"Worker", HostExportKind::Worker, 0},
    {"ttyGetWinSize", N::OsTtySize, 1}, {"ttySetRaw", N::OsTtyRaw, 1},
    {"signal", N::OsSignal, 2},
    {"setReadHandler", N::OsSetReadHandler, 2}, {"setWriteHandler", N::OsSetWriteHandler, 2},
    {"exec", N::OsExec, 1}, {"waitpid", N::OsWaitPid, 2}, {"kill", N::OsKill, 2},
    {"WNOHANG", HostExportKind::Number, WNOHANG},
    {"SIGABRT", HostExportKind::Number, SIGABRT}, {"SIGALRM", HostExportKind::Number, SIGALRM},
    {"SIGCHLD", HostExportKind::Number, SIGCHLD}, {"SIGCONT", HostExportKind::Number, SIGCONT},
    {"SIGFPE", HostExportKind::Number, SIGFPE}, {"SIGILL", HostExportKind::Number, SIGILL},
    {"SIGINT", HostExportKind::Number, SIGINT}, {"SIGPIPE", HostExportKind::Number, SIGPIPE},
    {"SIGQUIT", HostExportKind::Number, SIGQUIT}, {"SIGSEGV", HostExportKind::Number, SIGSEGV},
    {"SIGSTOP", HostExportKind::Number, SIGSTOP}, {"SIGTERM", HostExportKind::Number, SIGTERM},
    {"SIGTSTP", HostExportKind::Number, SIGTSTP}, {"SIGTTIN", HostExportKind::Number, SIGTTIN},
    {"SIGTTOU", HostExportKind::Number, SIGTTOU}, {"SIGUSR1", HostExportKind::Number, SIGUSR1},
    {"SIGUSR2", HostExportKind::Number, SIGUSR2},
#endif
};

std::string_view platformName() {
#if defined(__APPLE__)
    return "darwin";
#elif defined(_WIN32)
    return "win32";
#elif defined(__linux__)
    return "linux";
#elif defined(__FreeBSD__)
    return "freebsd";
#else
    return "unknown";
#endif
}

std::mutex &environmentMutex() {
    static std::mutex guard;
    return guard;
}
char **hostEnvironment() {
#if defined(__APPLE__)
    return *_NSGetEnviron();
#elif defined(_WIN32)
    return _environ;
#else
    return environ;
#endif
}
} // namespace

std::vector<std::string> hostEnvironmentSnapshot() {
    std::vector<std::string> result;
    std::lock_guard lock(environmentMutex());
    for (auto **entry = hostEnvironment(); entry && *entry; ++entry)
        result.emplace_back(*entry);
    return result;
}

HostModule hostModuleNamed(std::string_view name) {
    if (name == "std")
        return HostModule::Std;
    if (name == "os")
        return HostModule::Os;
    if (name == "bjson" || name == "./bjson.so")
        return HostModule::BinaryJson;
    return HostModule::None;
}

const char *hostModuleName(HostModule module) {
    switch (module) {
    case HostModule::Std: return "std";
    case HostModule::Os: return "os";
    case HostModule::BinaryJson: return "bjson";
    case HostModule::None: break;
    }
    throw std::logic_error("invalid host module");
}

std::span<const HostExport> hostModuleExports(HostModule module) {
    switch (module) {
    case HostModule::Std: return stdExports;
    case HostModule::Os: return osExports;
    case HostModule::BinaryJson: return binaryJsonExports;
    case HostModule::None: return {};
    }
    return {};
}

Value Machine::createHostExport(HostModule module, size_t index) {
    const auto &entry = hostModuleExports(module)[index];
    switch (entry.kind) {
    case HostExportKind::Function:
        return obj(nativeFunction(entry.name, N(entry.value), entry.arity));
    case HostExportKind::BinaryJsonFunction:
        return createBinaryJsonExport(*this, entry);
    case HostExportKind::Number:
        return Value::number(entry.value);
    case HostExportKind::Platform:
        return text(platformName());
    case HostExportKind::Worker:
        return hostWorkerConstructor();
    case HostExportKind::Stream: {
        std::FILE *streams[] = {stdin, stdout, stderr};
        return wrapFile(streams[entry.value], FileStream::Borrowed);
    }
    case HostExportKind::ErrorCodes: {
        auto *codes = plain(objectProto);
        for (auto [name, code] : {std::pair{"EINVAL", EINVAL}, {"EIO", EIO}, {"EACCES", EACCES},
             {"EEXIST", EEXIST}, {"ENOSPC", ENOSPC}, {"ENOSYS", ENOSYS}, {"EBUSY", EBUSY},
             {"ENOENT", ENOENT}, {"EPERM", EPERM}, {"EPIPE", EPIPE}, {"EBADF", EBADF}})
            codes->define(name, Value::number(code), false, false);
        return obj(codes);
    }
    }
    throw std::logic_error("invalid host module export");
}

Value Machine::hostModuleBuiltin(Native method, std::span<const Value> args) {
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto path = [&](size_t index) { return hostPath(key(arg(index))); };
    auto statusTuple = [&](Value output, const std::error_code &status) {
        const Value result[] = {output, Value::number(status.value())};
        return array(result);
    };
    switch (method) {
    case N::OsOpen:
    case N::OsClose:
    case N::OsSeek:
    case N::OsRead:
    case N::OsWrite:
    case N::OsIsTty:
    case N::OsTtySize:
    case N::OsTtyRaw:
    case N::OsDup:
    case N::OsDup2:
    case N::OsPipe:
    case N::OsGetPid:
        return hostDescriptorBuiltin(method, args);
    case N::OsStat:
    case N::OsLstat:
    case N::OsSymlink:
    case N::OsReadlink:
    case N::OsUtimes:
        return hostFilesystemBuiltin(method, args);
    case N::OsSetReadHandler:
    case N::OsSetWriteHandler:
        return hostIoBuiltin(method, arg(0), arg(1));
    case N::OsExec:
    case N::OsWaitPid:
    case N::OsKill:
        return hostProcessBuiltin(method, args);
    case N::OsSignal:
        return hostSignalBuiltin(arg(0), arg(1));
    case N::StdUrlGet:
        return hostUrlGet(args);
    case N::StdEvalScript: {
        if (args.size() < 2)
            return evaluateScript(arg(0));
        auto options = obj(toObject(arg(1)));
        bool barrier = truth(get(options, "backtrace_barrier"));
        return evaluateScript(arg(0), truth(get(options, "async")), "<evalScript>", barrier);
    }
    case N::StdLoadScript:
    case N::StdLoadFile: {
        const auto filename = path(0);
        std::string source;
        const auto status = readFileContents(filename, source);
        if (status != FileReadResult::Complete) {
            if (method == N::StdLoadFile)
                return Value::null();
            error("ReferenceError", status == FileReadResult::CannotOpen ? "cannot open script" : "cannot read script");
        }
        if (method == N::StdLoadFile)
            return hostOwnedText(std::move(source));
        return evaluateScript(text(source), false, hostPathBytes(filename));
    }
    case N::StdCollect:
        heap.requestCollection();
        return {};
    case N::StdGetEnv: {
        auto name = key(arg(0));
        std::lock_guard lock(environmentMutex());
        auto *value = std::getenv(name.c_str());
        return value ? hostText(value) : Value{};
    }
    case N::StdGetEnvironment: {
        auto *variables = plain(objectProto);
        for (const auto &entry : hostEnvironmentSnapshot()) {
            const std::string_view bytes(entry);
            const auto equals = bytes.find('=');
            if (equals != bytes.npos && equals != 0) {
                const auto name = utf8(decodeHostText(bytes.substr(0, equals)));
                variables->define(name, hostText(bytes.substr(equals + 1)));
            }
        }
        return obj(variables);
    }
    case N::StdSetEnv:
    case N::StdUnsetEnv: {
        auto name = key(arg(0));
        auto value = method == N::StdSetEnv ? key(arg(1)) : std::string{};
        std::lock_guard lock(environmentMutex());
#ifdef _WIN32
        const std::string_view nativeName(name.c_str());
        if (!nativeName.empty() && nativeName.find('=') == nativeName.npos)
            _putenv_s(name.c_str(), value.c_str());
#else
        if (method == N::StdSetEnv)
            setenv(name.c_str(), value.c_str(), 1);
        else
            unsetenv(name.c_str());
#endif
        return {};
    }
    case N::StdStrError:
        return text(std::strerror(int32_t(uint32(number(arg(0))))));
    case N::StdPuts:
        for (auto value : args) {
            const auto bytes = key(value);
            std::fwrite(bytes.data(), 1, bytes.size(), stdout);
        }
        return {};
    case N::StdParseExtJson:
        return jsonBuiltin(method, args);
    case N::StdPrintf: {
        const auto output = formatHost(args);
        return Value::number(std::fwrite(output.data(), 1, output.size(), stdout));
    }
    case N::StdSprintf:
        return formatHostString(args);
    case N::StdExit: {
        int status;
        try {
            status = int32_t(uint32(number(arg(0))));
        } catch (const Signal &) {
            status = -1;
        }
        if (agent.exitProcess)
            agent.exitProcess(status);
        throw HostExit(status);
    }
    case N::OsGetCwd:
    case N::OsRealPath: {
        std::error_code status;
        auto result = method == N::OsGetCwd ? std::filesystem::current_path(status)
                                            : std::filesystem::canonical(path(0), status);
        return statusTuple(hostText(status ? std::string{} : hostPathBytes(result)), status);
    }
    case N::OsReadDir: {
        std::error_code status;
        auto it = std::filesystem::directory_iterator(path(0), status);
        if (status)
            return statusTuple(array(), status);
        auto list = array();
        element(list.object(), 0, text("."));
        element(list.object(), 1, text(".."));
        const auto end = std::filesystem::directory_iterator{};
        for (; !status && it != end; it.increment(status))
            element(list.object(), list.object()->length, hostText(hostPathBytes(it->path().filename())));
        return statusTuple(list, status);
    }
    case N::OsChdir: {
        std::error_code status;
        std::filesystem::current_path(path(0), status);
        return Value::number(-status.value());
    }
    case N::OsMkdir: {
        auto target = path(0);
#ifdef _WIN32
        std::error_code status;
        bool created = std::filesystem::create_directory(target, status);
        return Value::number(status ? -status.value() : created ? 0 : -EEXIST);
#else
        auto mode = arg(1).is(Tag::Undefined) ? mode_t(0777) : mode_t(uint32(number(arg(1))));
        return Value::number(::mkdir(target.c_str(), mode) == 0 ? 0 : -errno);
#endif
    }
    case N::OsRemove:
    case N::OsRename: {
        auto target = path(0);
#ifdef _WIN32
        int result = method == N::OsRemove ? _wremove(target.c_str()) : _wrename(target.c_str(), path(1).c_str());
#else
        int result = method == N::OsRemove ? std::remove(target.c_str()) : std::rename(target.c_str(), path(1).c_str());
#endif
        return Value::number(result == 0 ? 0 : -errno);
    }
    case N::OsSetTimeout:
    case N::OsClearTimeout:
    case N::OsSleep:
    case N::OsSleepAsync:
        return hostTimerBuiltin(method, arg(0), arg(1));
    default:
        error("TypeError", "unknown host function");
    }
}
} // namespace rockjs
