#include "runtime/host_module.hpp"
#include "runtime/host_process.hpp"
#include "vm/machine.hpp"
#include <array>
#include <cerrno>
#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace rockjs {
#ifndef _WIN32
namespace {
struct ProcessOptions {
    bool block = true, usePath = true;
    std::optional<std::string> cwd;
    std::optional<uid_t> uid;
    std::optional<gid_t> gid;
    std::array<std::optional<int>, 3> descriptors;
};

std::vector<char *> pointers(std::vector<std::string> &strings) {
    std::vector<char *> result;
    result.reserve(strings.size() + 1);
    for (auto &value : strings)
        result.push_back(value.data());
    result.push_back(nullptr);
    return result;
}

std::vector<std::string> executablePaths(std::string_view file, bool search,
                                        const std::vector<std::string> &environment) {
    if (!search || file.find('/') != file.npos)
        return {std::string(file)};
    std::string_view path = "/usr/bin:/bin";
    for (const auto &entry : environment) {
        if (entry.starts_with("PATH=")) {
            path = std::string_view(entry).substr(5);
            break;
        }
    }
    std::vector<std::string> result;
    for (;;) {
        const auto colon = path.find(':');
        std::string section(path.substr(0, colon));
        if (!section.empty())
            section += '/';
        section += file;
        result.push_back(std::move(section));
        if (colon == path.npos)
            return result;
        path.remove_prefix(colon + 1);
    }
}

[[noreturn]] void executeChild(const ProcessOptions &options, std::vector<std::string> &paths,
                               char **args, char **environment) {
    // Only the calling thread survives fork. Use prebuilt data and
    // async-signal-safe system calls before exec.
    for (const auto &descriptor : options.descriptors)
        if (descriptor && fcntl(*descriptor, F_GETFD) < 0)
            _exit(127);
    int copies[3] = {-1, -1, -1};
    for (size_t i = 0; i < options.descriptors.size(); ++i) {
        if (options.descriptors[i] &&
            (copies[i] = fcntl(*options.descriptors[i], F_DUPFD, 3)) < 0)
            _exit(127);
    }
    for (int i = 0; i < 3; ++i) {
        if (copies[i] < 0)
            continue;
        if (dup2(copies[i], i) < 0)
            _exit(127);
        close(copies[i]);
    }
    if ((options.cwd && chdir(options.cwd->c_str()) != 0) ||
        (options.gid && *options.gid != gid_t(-1) && setgid(*options.gid) != 0) ||
        (options.uid && *options.uid != uid_t(-1) && setuid(*options.uid) != 0))
        _exit(127);
    for (auto &path : paths) {
        execve(path.c_str(), args, environment);
        if (errno != ENOENT && errno != ENOTDIR && errno != EACCES)
            break;
    }
    _exit(127);
}

struct SpawnResult {
    pid_t pid;
    int error;
};

SpawnResult spawnProcess(const ProcessOptions &options, std::string_view executable,
                         std::vector<std::string> &argv, std::vector<std::string> *environment) {
    auto inherited = hostEnvironmentSnapshot();
    auto paths = executablePaths(executable, options.usePath, inherited);
    auto arguments = pointers(argv);
    auto variables = pointers(environment ? *environment : inherited);
    const auto child = fork();
    if (child == 0)
        executeChild(options, paths, arguments.data(), variables.data());
    return {child, child < 0 ? errno : 0};
}

int waitForChild(pid_t child, int &status) {
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR)
            return errno;
    return 0;
}

struct CapturedPipe {
    int reader = -1, writer = -1;
    pid_t child = -1;

    ~CapturedPipe() {
        if (reader >= 0)
            close(reader);
        if (writer >= 0)
            close(writer);
        if (child > 0) {
            int status;
            waitForChild(child, status);
        }
    }
};
} // namespace
#endif

std::optional<std::string> captureHostCommand(std::vector<std::string> arguments) {
#ifndef _WIN32
    if (arguments.empty())
        return {};
    int descriptors[2];
    if (pipe(descriptors) != 0)
        return {};
    CapturedPipe output{descriptors[0], descriptors[1]};
    if (fcntl(output.reader, F_SETFD, FD_CLOEXEC) < 0 || fcntl(output.writer, F_SETFD, FD_CLOEXEC) < 0)
        return {};
    ProcessOptions options;
    options.descriptors[1] = output.writer;
    output.child = spawnProcess(options, arguments.front(), arguments, nullptr).pid;
    if (output.child < 0)
        return {};
    close(output.writer);
    output.writer = -1;
    std::string captured;
    std::array<char, 16384> bytes;
    for (;;) {
        const auto count = read(output.reader, bytes.data(), bytes.size());
        if (count < 0) {
            if (errno == EINTR)
                continue;
            return {};
        }
        if (count == 0)
            break;
        captured.append(bytes.data(), size_t(count));
    }
    int status;
    const int failed = waitForChild(output.child, status);
    output.child = -1;
    if (failed || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return {};
    return captured;
#else
    (void)arguments;
    return {};
#endif
}

Value Machine::hostProcessBuiltin(Native method, std::span<const Value> args) {
#ifndef _WIN32
    using N = Native;
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto integer = [&](Value value) { return int32_t(uint32(number(value))); };
    if (method == N::OsKill) {
        const auto id = integer(arg(0));
        const auto signal = integer(arg(1));
        return Value::number(kill(id, signal) == 0 ? 0 : -errno);
    }
    if (method == N::OsWaitPid) {
        const auto id = integer(arg(0));
        const auto flags = integer(arg(1));
        int status = 0;
        const auto child = waitpid(id, &status, flags);
        const Value result[] = {Value::number(child < 0 ? -errno : child), Value::number(status)};
        return array(result);
    }
    const auto input = arg(0);
    const auto length = integer(get(input, "length"));
    if (length <= 0)
        error("TypeError", "invalid number of arguments");
    std::vector<std::string> argv;
    argv.reserve(size_t(length));
    for (int i = 0; i < length; ++i)
        argv.push_back(key(get(input, std::to_string(i))));
    auto executable = argv.front();
    ProcessOptions properties;
    std::optional<std::vector<std::string>> environment;
    const auto options = arg(1);
    if (args.size() > 1) {
        const auto block = get(options, "block");
        if (!block.is(Tag::Undefined))
            properties.block = truth(block);
        const auto search = get(options, "usePath");
        if (!search.is(Tag::Undefined))
            properties.usePath = truth(search);
        const auto file = get(options, "file");
        if (!file.is(Tag::Undefined))
            executable = key(file);
        const auto cwd = get(options, "cwd");
        if (!cwd.is(Tag::Undefined))
            properties.cwd = key(cwd);
        constexpr std::array names{"stdin", "stdout", "stderr"};
        for (size_t i = 0; i < names.size(); ++i) {
            const auto stream = get(options, names[i]);
            if (!stream.is(Tag::Undefined))
                properties.descriptors[i] = integer(stream);
        }
        const auto variables = get(options, "env");
        if (!variables.is(Tag::Undefined)) {
            if (!variables.is(Tag::Object))
                error("TypeError", "not an object");
            auto *object = variables.object();
            const size_t previous = pins.size();
            struct Root {
                std::vector<Value> &pins;
                size_t size;
                ~Root() { pins.resize(size); }
            } root{pins, previous};
            pins.push_back(obj(object));
            environment.emplace();
            for (const auto &name : keys(object))
                environment->push_back(name + "=" + key(get(obj(object), name)));
        }
        const auto user = get(options, "uid");
        if (!user.is(Tag::Undefined))
            properties.uid = uid_t(integer(user));
        const auto group = get(options, "gid");
        if (!group.is(Tag::Undefined))
            properties.gid = gid_t(integer(group));
    }
    const auto child = spawnProcess(properties, executable, argv, environment ? &*environment : nullptr);
    if (child.pid < 0)
        return Value::number(-child.error);
    if (!properties.block)
        return Value::number(child.pid);
    int status;
    if (const int failed = waitForChild(child.pid, status); failed)
        return Value::number(-failed);
    return Value::number(WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status));
#else
    (void)method;
    (void)args;
    error("TypeError", "native process operations are unavailable");
#endif
}
} // namespace rockjs
