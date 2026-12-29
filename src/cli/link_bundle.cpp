#include "cli/link_bundle.hpp"
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>
#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

namespace rockjs::cli {
namespace fs = std::filesystem;
namespace {
fs::path directory(const fs::path &self) {
#ifdef __APPLE__
    uint32_t count = 0;
    _NSGetExecutablePath(nullptr, &count);
    std::vector<char> name(count);
    if (count && !_NSGetExecutablePath(name.data(), &count))
        return fs::canonical(name.data()).parent_path();
#elif defined(__linux__)
    std::error_code ec;
    auto target = fs::read_symlink("/proc/self/exe", ec);
    if (!ec)
        return target.parent_path();
#elif defined(_WIN32)
    std::vector<wchar_t> name(32768);
    auto count = GetModuleFileNameW(nullptr, name.data(), DWORD(name.size()));
    if (count && count < name.size())
        return fs::path(name.data()).parent_path();
#endif
    return fs::absolute(self).parent_path();
}
fs::path findLibrary(const fs::path &self) {
    const auto base = directory(self);
    for (const auto &dir : {base, base.parent_path() / "lib", base.parent_path() / "lib64"}) {
        auto path = dir / ROCKJS_LIBRARY_FILE;
        if (fs::is_regular_file(path))
            return path;
    }
    throw std::runtime_error("cannot find the rockjs engine library beside rockjsc or in the installation");
}
class Scratch {
  public:
    fs::path directory;
    Scratch() {
#ifdef _WIN32
        auto temp = fs::temp_directory_path();
        for (int i = 0; i < 64; ++i) {
            directory = temp / ("rockjsc-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(i));
            if (fs::create_directory(directory))
                return;
        }
        throw std::runtime_error("cannot create compilation directory");
#else
        auto pattern = (fs::temp_directory_path() / "rockjsc-XXXXXX").string();
        if (!mkdtemp(pattern.data()))
            throw std::system_error(errno, std::generic_category(), "mkdtemp");
        directory = pattern;
#endif
    }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(directory, ignored);
    }
};
void invoke(std::vector<std::string> args) {
    std::vector<char *> command;
    for (auto &arg : args)
        command.push_back(arg.data());
    command.push_back(nullptr);
#ifdef _WIN32
    if (_spawnvp(_P_WAIT, command[0], command.data()) != 0)
        throw std::runtime_error("host linker failed");
#else
    pid_t pid;
    auto error = posix_spawnp(&pid, command[0], nullptr, nullptr, command.data(), environ);
    if (error)
        throw std::system_error(error, std::generic_category(), "cannot invoke host compiler");
    int status = 0;
    while (waitpid(pid, &status, 0) == -1)
        if (errno != EINTR)
            throw std::system_error(errno, std::generic_category(), "waitpid");
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        throw std::runtime_error("host linker failed");
#endif
}
} // namespace

void linkBundle(const fs::path &self, const fs::path &output, const std::function<void(std::ostream &)> &write) {
    Scratch scratch;
    auto source = scratch.directory / "main.cpp";
    std::ofstream file;
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file.open(source);
    write(file);
    file.close();
    const auto *compiler = std::getenv("CXX");
    std::vector<std::string> arguments{compiler && *compiler ? compiler : ROCKJS_HOST_COMPILER};
#ifdef _MSC_VER
    arguments.insert(arguments.end(), {"/nologo", "/std:c++20", "/EHsc", "/O2", source.string(),
                                      findLibrary(self).string(), "/Fo" + scratch.directory.string() + "\\",
                                      "/Fe" + fs::absolute(output).string()});
#else
#ifdef __APPLE__
#if defined(__x86_64__)
    arguments.insert(arguments.end(), {"-arch", "x86_64"});
#else
    arguments.insert(arguments.end(), {"-arch", "arm64"});
#endif
    arguments.emplace_back("-Wl,-dead_strip");
#endif
#ifdef ROCKJS_SANITIZERS
    arguments.emplace_back(ROCKJS_SANITIZERS);
#endif
    arguments.insert(arguments.end(), {"-std=c++20", "-O2", "-pthread", source.string(),
                                      findLibrary(self).string(), "-o", fs::absolute(output).string()});
#endif
    invoke(std::move(arguments));
}
} // namespace rockjs::cli
