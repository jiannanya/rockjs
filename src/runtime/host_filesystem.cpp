#include "runtime/host_module.hpp"
#include "runtime/host_path.hpp"
#include "vm/machine.hpp"
#include <array>
#include <cerrno>
#include <sys/stat.h>
#ifdef _WIN32
#include <sys/utime.h>
#else
#include <sys/time.h>
#endif

namespace rockjs {
namespace {
#ifndef _WIN32
double milliseconds(timespec time) {
    return double(time.tv_sec) * 1000 + time.tv_nsec / 1000000;
}

timeval fileTime(uint64_t milliseconds) {
    timeval time{};
    time.tv_sec = decltype(time.tv_sec)(milliseconds / 1000);
    time.tv_usec = decltype(time.tv_usec)((milliseconds % 1000) * 1000);
    return time;
}
#endif
} // namespace

Value Machine::hostFilesystemBuiltin(Native method, std::span<const Value> args) {
    using N = Native;
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto path = [&](size_t index) { return hostPath(key(arg(index))); };
    auto status = [&](Value data, int failure) {
        const Value result[] = {data, Value::number(failure)};
        return array(result);
    };
    const auto file = path(0);
    switch (method) {
    case N::OsStat:
    case N::OsLstat: {
#ifdef _WIN32
        struct _stat64 information;
        if (_wstat64(file.c_str(), &information) != 0)
            return status(Value::null(), errno);
        const double blocks = 0;
        const double atime = double(information.st_atime) * 1000;
        const double mtime = double(information.st_mtime) * 1000;
        const double ctime = double(information.st_ctime) * 1000;
#else
        struct stat information;
        const auto result = method == N::OsStat ? ::stat(file.c_str(), &information)
                                               : ::lstat(file.c_str(), &information);
        if (result != 0)
            return status(Value::null(), errno);
        const double blocks = double(information.st_blocks);
#ifdef __APPLE__
        const double atime = milliseconds(information.st_atimespec);
        const double mtime = milliseconds(information.st_mtimespec);
        const double ctime = milliseconds(information.st_ctimespec);
#else
        const double atime = milliseconds(information.st_atim);
        const double mtime = milliseconds(information.st_mtim);
        const double ctime = milliseconds(information.st_ctim);
#endif
#endif
        auto *entry = plain(objectProto);
        constexpr std::array names{"dev", "ino", "mode", "nlink", "uid", "gid", "rdev",
                                   "size", "blocks", "atime", "mtime", "ctime"};
        const std::array numbers{double(information.st_dev), double(information.st_ino),
            double(information.st_mode), double(information.st_nlink), double(information.st_uid),
            double(information.st_gid), double(information.st_rdev), double(information.st_size),
            blocks, atime, mtime, ctime};
        for (size_t i = 0; i < names.size(); ++i)
            entry->define(names[i], Value::constant(numbers[i]));
        return status(obj(entry), 0);
    }
    case N::OsSymlink: {
        std::error_code failure;
        std::filesystem::create_symlink(file, path(1), failure);
        return Value::number(-failure.value());
    }
    case N::OsReadlink: {
        std::error_code failure;
        const auto target = std::filesystem::read_symlink(file, failure);
        return status(hostText(hostPathBytes(target)), failure.value());
    }
    case N::OsUtimes: {
        // The host module interprets timestamps as unsigned milliseconds.
        const auto accessed = uint64_t(hostInt64(number(arg(1))));
        const auto modified = uint64_t(hostInt64(number(arg(2))));
#ifdef _WIN32
        // The Microsoft CRT takes a mutable buffer, unlike POSIX utimes.
        __utimbuf64 times{int64_t(accessed / 1000), int64_t(modified / 1000)};
        const auto result = _wutime64(file.c_str(), &times);
#else
        const timeval times[] = {fileTime(accessed), fileTime(modified)};
        const auto result = ::utimes(file.c_str(), times);
#endif
        return Value::number(result == 0 ? 0 : -errno);
    }
    default:
        error("TypeError", "unknown filesystem method");
    }
}
} // namespace rockjs
